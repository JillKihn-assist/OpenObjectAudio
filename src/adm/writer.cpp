// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_writer.hpp"

#include <adm/adm.hpp>
#include <adm/common_definitions.hpp>
#include <adm/private/rapidxml_formatter.hpp>
#include <adm/utilities/object_creation.hpp>
#include <adm/write.hpp>
#include <bw64/bw64.hpp>
// utf_traits is header-only. Suppress Boost.Locale auto-linking on MSVC.
#define BOOST_LOCALE_NO_LIB
#include <boost/locale/utf.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <limits>
#include <locale>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ooa {

AdmWriterError::AdmWriterError(AdmWriterErrorKind kind, const std::string& message)
    : std::runtime_error(message), kind_(kind) {}
AdmWriterError::~AdmWriterError() noexcept = default;

namespace {

constexpr auto version_attribute = R"( version="ITU-R_BS.2076-2")";

[[noreturn]] void fail(AdmWriterErrorKind kind, const std::string& message) {
    throw AdmWriterError(kind, message);
}

[[noreturn]] void invalid(const std::string& message) { fail(AdmWriterErrorKind::invalid_argument, message); }

std::uint16_t bits(AdmWriterSampleFormat format) {
    switch (format) {
    case AdmWriterSampleFormat::int16: return 16;
    case AdmWriterSampleFormat::int24: return 24;
    case AdmWriterSampleFormat::int32: return 32;
    }
    invalid("unknown sample format");
}

// BS.2051 layouts whose common definitions packs are DirectSpeakers.
bool direct_speakers_layout(const std::string& layout) {
    static const std::set<std::string> layouts{
        "0+1+0", "0+2+0", "0+5+0", "2+5+0", "4+5+0", "4+5+1", "3+7+0", "4+9+0", "9+10+3", "0+7+0", "4+7+0"};
    return layouts.contains(layout);
}

// XML 1.0 Char production. The UTF-8 decoder also excludes surrogates.
void validate_name(std::string_view name, const std::string& where) {
    if (name.empty()) invalid(where + " has no name");
    auto it = name.begin();
    while (it != name.end()) {
        const auto c = boost::locale::utf::utf_traits<char>::decode(it, name.end());
        if ((c < 0x20 && c != 9 && c != 10 && c != 13) || c == 0xfffe || c == 0xffff || c > 0x10ffff)
            invalid(where + ": name must be UTF-8 text allowed in XML 1.0");
    }
}

// Compare the two spellings using the same six-place formatter as the XML writer.
double rounded_gain(double value) {
    std::istringstream text(adm::xml::detail::toString(value));
    text.imbue(std::locale::classic());
    double rounded{};
    text >> rounded;
    return rounded;
}

adm::Gain written_gain(double gain) {
    if (gain == 0) return adm::Gain::fromLinear(0);
    const auto db = 20 * std::log10(gain);
    const auto linear_error = std::abs(rounded_gain(gain) - gain);
    const auto db_error = std::abs(std::pow(10.0, rounded_gain(db) / 20) - gain);
    return linear_error <= db_error ? adm::Gain::fromLinear(gain) : adm::Gain::fromDb(db);
}

// ADM clock times have two hour digits: the last representable sample
// starts before 100 hours.
std::uint64_t last_sample(std::uint32_t rate) { return 360'000ull * rate - 1; }

adm::Time sample_time(std::uint64_t sample, std::uint32_t rate) {
    return adm::FractionalTime(static_cast<std::int64_t>(sample), rate);
}

// The interpolationLength libadm writes for this many samples, when it
// states exactly that length: seconds with five decimals.
std::optional<std::chrono::nanoseconds> exact_interpolation(std::uint64_t samples, std::uint32_t rate) {
    // Split off whole seconds before scaling the remainder. The ADM clock
    // bound keeps the total within 100 hours, including at high sample rates.
    const auto fraction = (samples % rate) * 100'000;
    if (fraction % rate) return std::nullopt;
    return std::chrono::seconds(samples / rate) + std::chrono::microseconds(fraction / rate * 10);
}

bool finite(double value) { return std::isfinite(value); }

void validate(const AdmWriterDescription& description) {
    if (description.sample_rate == 0) invalid("sample rate must be positive");
    (void)bits(description.sample_format);
    if (description.items.empty()) invalid("at least one item is required");
    if (description.programmes.empty()) invalid("at least one programme is required");
    std::vector<bool> presented(description.items.size());
    for (std::size_t p = 0; p < description.programmes.size(); ++p) {
        const auto& programme = description.programmes[p];
        validate_name(programme.name, "programme " + std::to_string(p));
        if (programme.items.empty()) invalid("programme " + std::to_string(p) + " presents no item");
        std::set<std::size_t> seen;
        for (const auto item : programme.items) {
            if (item >= description.items.size())
                invalid("programme " + std::to_string(p) + " refers to item " + std::to_string(item) +
                        ", which does not exist");
            if (!seen.insert(item).second)
                invalid("programme " + std::to_string(p) + " lists item " + std::to_string(item) + " twice");
            presented[item] = true;
        }
    }
    for (std::size_t i = 0; i < description.items.size(); ++i) {
        const auto where = "item " + std::to_string(i);
        if (!presented[i]) invalid(where + " is in no programme");
        if (const auto* bed = std::get_if<AdmWriterBed>(&description.items[i])) {
            validate_name(bed->name, where);
            if (!direct_speakers_layout(bed->layout))
                invalid(where + ": no DirectSpeakers common definitions for layout '" + bed->layout + "'");
            continue;
        }
        const auto& object = std::get<AdmWriterObject>(description.items[i]);
        validate_name(object.name, where);
        if (object.blocks.empty()) invalid(where + " has no block");
        std::uint64_t previous_end{};
        for (std::size_t b = 0; b < object.blocks.size(); ++b) {
            const auto& block = object.blocks[b];
            const auto at = where + " block " + std::to_string(b);
            if (block.duration == 0) invalid(at + " has no duration");
            if (block.start > last_sample(description.sample_rate) ||
                block.duration > last_sample(description.sample_rate) - block.start)
                invalid(at + " ends at or after 100 hours, which ADM time cannot state");
            if (block.start < previous_end) invalid(at + " starts before the preceding block ends");
            previous_end = block.start + block.duration;
            if (!finite(block.azimuth) || block.azimuth < -180 || block.azimuth > 180)
                invalid(at + ": azimuth must be within -180 to 180 degrees");
            if (!finite(block.elevation) || block.elevation < -90 || block.elevation > 90)
                invalid(at + ": elevation must be within -90 to 90 degrees");
            if (!finite(block.distance) || block.distance < 0 || block.distance > 1)
                invalid(at + ": distance must be within 0 to 1");
            if (!finite(block.gain) || block.gain < 0) invalid(at + ": gain must be finite and non-negative");
            if (block.jump_interpolation) {
                if (*block.jump_interpolation > block.duration)
                    invalid(at + ": the interpolation is longer than the block");
                if (!exact_interpolation(*block.jump_interpolation, description.sample_rate))
                    invalid(at + ": the interpolation length is not a whole number of 10-microsecond steps "
                            "that the AXML states exactly");
            }
        }
    }
}

std::filesystem::path temporary_beside(const std::filesystem::path& path) {
    std::random_device random;
    std::ostringstream suffix;
    suffix.imbue(std::locale::classic());
    suffix << ".ooa-partial-" << std::hex << random() << random();
    auto temporary = path;
    temporary += suffix.str();
    return temporary;
}

// Keep a reservation on the exact file throughout the write. If the host
// moves it away, a replacement at that name belongs to somebody else.
class TemporaryFile {
public:
    explicit TemporaryFile(const std::filesystem::path& target) : path(temporary_beside(target)) {
#ifdef _WIN32
        handle = CreateFileW(path.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, sharing, nullptr,
                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "create BW64 temporary file");
#else
        descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (descriptor < 0)
            throw std::system_error(errno, std::generic_category(), "create BW64 temporary file");
#endif
    }

    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;

    ~TemporaryFile() noexcept {
        if (!published && owns_path()) {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
#ifdef _WIN32
        CloseHandle(handle);
#else
        ::close(descriptor);
#endif
    }

    void publish(const std::filesystem::path& target) {
        if (!owns_path()) throw std::runtime_error("BW64 temporary file was moved or replaced");
        std::filesystem::rename(path, target);
        published = true;
    }

    const std::filesystem::path path;

private:
    bool owns_path() const noexcept {
#ifdef _WIN32
        HANDLE current = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, sharing, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (current == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION original{}, found{};
        const bool match = GetFileInformationByHandle(handle, &original) && GetFileInformationByHandle(current, &found) &&
                           original.dwVolumeSerialNumber == found.dwVolumeSerialNumber &&
                           original.nFileIndexHigh == found.nFileIndexHigh && original.nFileIndexLow == found.nFileIndexLow;
        CloseHandle(current);
        return match;
#else
        struct stat original{}, found{};
        return ::fstat(descriptor, &original) == 0 && ::lstat(path.c_str(), &found) == 0 &&
               original.st_dev == found.st_dev && original.st_ino == found.st_ino;
#endif
    }

    bool published{};
#ifdef _WIN32
    static constexpr DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE handle;
#else
    int descriptor;
#endif
};

struct Track {
    std::size_t item{};
    std::shared_ptr<adm::AudioTrackUid> uid;
    std::optional<std::string> label;
};

} // namespace

struct AdmWriter::Impl {
    enum class State { open, finished, failed };

    std::filesystem::path path;
    std::optional<TemporaryFile> temporary;
    AdmWriterDescription description;
    std::shared_ptr<adm::Document> document;
    std::vector<std::shared_ptr<adm::AudioProgramme>> programmes;
    std::vector<std::shared_ptr<adm::AudioObject>> objects;
    std::vector<Track> tracks;
    std::unique_ptr<bw64::Bw64Writer> bw64;
    std::vector<float> interleaved;
    std::uint64_t frames{};
    State state{State::open};

    void build_document();
    std::shared_ptr<bw64::ChnaChunk> chna() const;
    std::string axml() const;
    ~Impl() noexcept { discard(); }
    void discard() noexcept;
    void require_open() const {
        if (state != State::open) fail(AdmWriterErrorKind::invalid_state, "the writer is no longer open");
    }
};

void AdmWriter::Impl::build_document() {
    document = adm::Document::create();
    adm::addCommonDefinitionsTo(document);
    const auto rate = description.sample_rate;
    std::vector<std::shared_ptr<adm::AudioContent>> contents;
    for (std::size_t i = 0; i < description.items.size(); ++i) {
        std::shared_ptr<adm::AudioObject> object;
        if (const auto* bed = std::get_if<AdmWriterBed>(&description.items[i])) {
            const auto holder = adm::addSimpleCommonDefinitionsObjectTo(document, bed->name, bed->layout);
            object = holder.audioObject;
            // The table is returned by value.
            const auto labels = adm::speakerLabelsLookupTable();
            for (const auto& label : labels.at(bed->layout)) {
                tracks.push_back({i, holder.audioTrackUids.at(label), label});
            }
        } else {
            const auto& source = std::get<AdmWriterObject>(description.items[i]);
            const auto holder = adm::addSimpleObjectTo(document, source.name);
            object = holder.audioObject;
            for (const auto& block : source.blocks) {
                adm::AudioBlockFormatObjects format(
                    adm::SphericalPosition(adm::Azimuth(static_cast<float>(block.azimuth)),
                                           adm::Elevation(static_cast<float>(block.elevation)),
                                           adm::Distance(static_cast<float>(block.distance))),
                    adm::Rtime(sample_time(block.start, rate)), adm::Duration(sample_time(block.duration, rate)));
                if (block.gain != 1.0) format.set(written_gain(block.gain));
                if (block.jump_interpolation) {
                    format.set(adm::JumpPosition(adm::JumpPositionFlag(true),
                        adm::InterpolationLength(*exact_interpolation(*block.jump_interpolation, rate))));
                }
                holder.audioChannelFormat->add(format);
            }
            tracks.push_back({i, holder.audioTrackUid, std::nullopt});
        }
        auto content = adm::AudioContent::create(adm::AudioContentName(object->get<adm::AudioObjectName>().get()));
        content->addReference(object);
        document->add(content);
        objects.push_back(std::move(object));
        contents.push_back(std::move(content));
    }
    for (const auto& source : description.programmes) {
        auto programme = adm::AudioProgramme::create(adm::AudioProgrammeName(source.name),
                                                     adm::Start(sample_time(0, rate)));
        for (const auto item : source.items) programme->addReference(contents[item]);
        document->add(programme);
        programmes.push_back(std::move(programme));
    }
}

std::shared_ptr<bw64::ChnaChunk> AdmWriter::Impl::chna() const {
    auto chunk = std::make_shared<bw64::ChnaChunk>();
    for (std::size_t t = 0; t < tracks.size(); ++t) {
        const auto& uid = tracks[t].uid;
        chunk->addAudioId(bw64::AudioId(static_cast<std::uint16_t>(t + 1),
            adm::formatId(uid->get<adm::AudioTrackUidId>()),
            adm::formatId(uid->getReference<adm::AudioTrackFormat>()->get<adm::AudioTrackFormatId>()),
            adm::formatId(uid->getReference<adm::AudioPackFormat>()->get<adm::AudioPackFormatId>())));
    }
    return chunk;
}

std::string AdmWriter::Impl::axml() const {
    std::ostringstream stream;
    adm::writeXml(stream, document);
    auto xml = std::move(stream).str();
    // libadm states no BS.2076 version; fractional times need version 2.
    constexpr std::string_view element = "<audioFormatExtended>";
    const auto at = xml.find(element);
    if (at == std::string::npos || xml.find(element, at + 1) != std::string::npos)
        fail(AdmWriterErrorKind::invalid_state, "libadm wrote an unexpected audioFormatExtended element");
    xml.insert(at + element.size() - 1, version_attribute);
    return xml;
}

void AdmWriter::Impl::discard() noexcept {
    if (bw64) {
        try {
            bw64->close();
        } catch (...) {
        }
        bw64.reset();
    }
    temporary.reset();
}

AdmWriter::AdmWriter(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

AdmWriter::~AdmWriter() noexcept = default;

std::unique_ptr<AdmWriter> AdmWriter::create(const std::filesystem::path& path, AdmWriterDescription description) {
    using Path = std::filesystem::path;
    if (path.empty() || path.native().find(Path::value_type{}) != Path::string_type::npos)
        invalid("output path must be nonempty and contain no NUL");
    validate(description);
    auto impl = std::make_unique<Impl>();
    std::error_code path_error;
    impl->path = std::filesystem::absolute(path, path_error);
    if (path_error) fail(AdmWriterErrorKind::io, path_error.message());
    impl->description = std::move(description);
    impl->build_document();
    // The format chunk's 16-bit block alignment and 32-bit byte rate.
    const auto block_align = impl->tracks.size() * (bits(impl->description.sample_format) / 8);
    if (block_align > std::numeric_limits<std::uint16_t>::max() ||
        std::uint64_t{impl->description.sample_rate} * block_align > std::numeric_limits<std::uint32_t>::max())
        invalid("too many physical tracks for the sample rate and format");
    try {
        impl->temporary.emplace(impl->path);
        impl->bw64 = std::make_unique<bw64::Bw64Writer>(impl->temporary->path,
            static_cast<std::uint16_t>(impl->tracks.size()), impl->description.sample_rate,
            bits(impl->description.sample_format), std::vector<std::shared_ptr<bw64::Chunk>>{impl->chna()});
    } catch (const std::runtime_error& error) {
        fail(AdmWriterErrorKind::io, error.what());
    }
    return std::unique_ptr<AdmWriter>(new AdmWriter(std::move(impl)));
}

std::uint32_t AdmWriter::channels() const noexcept { return static_cast<std::uint32_t>(impl_->tracks.size()); }

std::uint64_t AdmWriter::frames_written() const noexcept { return impl_->frames; }

void AdmWriter::write(const float* const* planes, std::uint32_t frames) {
    impl_->require_open();
    if (frames == 0) return;
    if (!planes) invalid("planes is null");
    if (frames > last_sample(impl_->description.sample_rate) - impl_->frames)
        invalid("the programme would reach 100 hours, which ADM time cannot state");
    const auto channels = impl_->tracks.size();
    for (std::size_t c = 0; c < channels; ++c) {
        if (!planes[c]) invalid("plane " + std::to_string(c) + " is null");
        for (std::uint32_t i = 0; i < frames; ++i) {
            if (!std::isfinite(planes[c][i]))
                invalid("plane " + std::to_string(c) + " has a non-finite sample at " + std::to_string(i));
        }
    }
    constexpr std::uint32_t chunk_frames = 4096;
    auto& interleaved = impl_->interleaved;
    interleaved.resize(static_cast<std::size_t>(std::min(frames, chunk_frames)) * channels);
    for (std::uint32_t done = 0; done < frames;) {
        const auto count = std::min(frames - done, chunk_frames);
        for (std::uint32_t i = 0; i < count; ++i) {
            for (std::size_t c = 0; c < channels; ++c) interleaved[i * channels + c] = planes[c][done + i];
        }
        try {
            impl_->bw64->write(interleaved.data(), count);
        } catch (const std::runtime_error& error) {
            impl_->state = Impl::State::failed;
            impl_->discard();
            fail(AdmWriterErrorKind::io, error.what());
        }
        done += count;
        impl_->frames += count;
    }
}

AdmWriteResult AdmWriter::finish() {
    impl_->require_open();
    auto& impl = *impl_;
    for (std::size_t i = 0; i < impl.description.items.size(); ++i) {
        const auto* object = std::get_if<AdmWriterObject>(&impl.description.items[i]);
        if (!object) continue;
        const auto& last = object->blocks.back();
        if (last.start + last.duration > impl.frames)
            fail(AdmWriterErrorKind::invalid_state, "item " + std::to_string(i) + " has a block ending at sample " +
                std::to_string(last.start + last.duration) + ", after the " + std::to_string(impl.frames) +
                " frames written");
    }
    AdmWriteResult result;
    result.frames = impl.frames;
    for (const auto& programme : impl.programmes)
        result.programme_ids.push_back(adm::formatId(programme->get<adm::AudioProgrammeId>()));
    for (const auto& object : impl.objects)
        result.object_ids.push_back(adm::formatId(object->get<adm::AudioObjectId>()));
    for (std::size_t t = 0; t < impl.tracks.size(); ++t) {
        const auto& track = impl.tracks[t];
        const auto format = track.uid->getReference<adm::AudioTrackFormat>();
        const auto channel = format->getReference<adm::AudioStreamFormat>()->getReference<adm::AudioChannelFormat>();
        result.tracks.push_back({static_cast<std::uint32_t>(t + 1), track.item,
            adm::formatId(track.uid->get<adm::AudioTrackUidId>()),
            adm::formatId(format->get<adm::AudioTrackFormatId>()),
            adm::formatId(track.uid->getReference<adm::AudioPackFormat>()->get<adm::AudioPackFormatId>()),
            adm::formatId(channel->get<adm::AudioChannelFormatId>()), track.label});
    }
    for (const auto& programme : impl.programmes) {
        programme->set(adm::End(sample_time(impl.frames, impl.description.sample_rate)));
    }
    result.axml = impl.axml();
    // Publish only after the container is complete and closed.
    try {
        impl.bw64->setAxmlChunk(std::make_shared<bw64::AxmlChunk>(result.axml));
        impl.bw64->close();
        impl.bw64.reset();
        impl.temporary->publish(impl.path);
        impl.temporary.reset();
    } catch (const std::runtime_error& error) {
        impl.state = Impl::State::failed;
        impl.discard();
        fail(AdmWriterErrorKind::io, error.what());
    }
    impl.state = Impl::State::finished;
    return result;
}

} // namespace ooa
