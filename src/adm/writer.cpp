// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_writer.hpp"

#include <adm/adm.hpp>
#include <adm/common_definitions.hpp>
#include <adm/utilities/object_creation.hpp>
#include <adm/write.hpp>
#include <bw64/bw64.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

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

// libadm writes a fractional time's sample count without leading zeros
// ("00:00:00.480S48000"); BS.2076-2 gives it as many digits as the rate
// ("00:00:00.00480S48000"), and AdmReader requires that.
std::string pad_fractional_times(const std::string& xml) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::string out;
    out.reserve(xml.size() + xml.size() / 8);
    std::size_t at = 0;
    while (true) {
        const auto quote = xml.find("=\"", at);
        if (quote == std::string::npos) break;
        const auto begin = quote + 2;
        out.append(xml, at, begin - at);
        at = begin;
        const auto close = xml.find('"', begin);
        if (close == std::string::npos) break;
        const std::string_view value(xml.data() + begin, close - begin);
        const auto s = value.find('S');
        const bool clock = value.size() > 9 && value[2] == ':' && value[5] == ':' && value[8] == '.';
        if (!clock || s == std::string_view::npos || s <= 9) continue;
        const auto numerator = value.substr(9, s - 9), rate = value.substr(s + 1);
        if (!std::all_of(numerator.begin(), numerator.end(), digit) || rate.empty() ||
            !std::all_of(rate.begin(), rate.end(), digit) || numerator.size() > rate.size())
            continue;
        out.append(value.substr(0, 9)).append(rate.size() - numerator.size(), '0').append(value.substr(9));
        at = close;
    }
    out.append(xml, at, std::string::npos);
    return out;
}

// libadm writes a gain with std::to_string, six decimals. Of the linear and
// the dB spelling, take the one that reads back nearer: linear keeps values
// such as 0.5 exact, dB keeps small gains such as 1e-7 from becoming 0.
adm::Gain written_gain(double gain) {
    if (gain == 0) return adm::Gain::fromLinear(0);
    const auto db = 20 * std::log10(gain);
    const auto linear_error = std::abs(std::stod(std::to_string(gain)) - gain);
    const auto db_error = std::abs(std::pow(10.0, std::stod(std::to_string(db)) / 20) - gain);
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
    // A whole number of 10-microsecond steps is a whole number of nanoseconds.
    const auto steps = samples * 100'000;
    if (samples > std::numeric_limits<std::uint64_t>::max() / 100'000 || steps % rate) return std::nullopt;
    const auto length = std::chrono::nanoseconds(static_cast<std::int64_t>(steps / rate * 10'000));
    const auto text = adm::formatInterpolationLength(adm::InterpolationLength(length));
    // Compare the written decimal with the length in 10-microsecond steps.
    const auto point = text.find('.');
    if (point == std::string::npos || text.size() - point - 1 != 5) return std::nullopt;
    std::uint64_t written{};
    for (const char c : text) {
        if (c == '.') continue;
        if (c < '0' || c > '9' || written > std::numeric_limits<std::uint64_t>::max() / 10) return std::nullopt;
        written = written * 10 + static_cast<unsigned>(c - '0');
    }
    if (written != steps / rate) return std::nullopt;
    return length;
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
        if (programme.name.empty()) invalid("programme " + std::to_string(p) + " has no name");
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
            if (bed->name.empty()) invalid(where + " has no name");
            if (!direct_speakers_layout(bed->layout))
                invalid(where + ": no DirectSpeakers common definitions for layout '" + bed->layout + "'");
            continue;
        }
        const auto& object = std::get<AdmWriterObject>(description.items[i]);
        if (object.name.empty()) invalid(where + " has no name");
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
    suffix << ".ooa-partial-" << std::hex << random() << random();
    auto temporary = path;
    temporary += suffix.str();
    return temporary;
}

struct Track {
    std::size_t item{};
    std::shared_ptr<adm::AudioTrackUid> uid;
    std::optional<std::string> label;
};

} // namespace

struct AdmWriter::Impl {
    enum class State { open, finished, failed };

    std::filesystem::path path, temporary;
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
    auto xml = pad_fractional_times(stream.str());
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
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
}

AdmWriter::AdmWriter(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

AdmWriter::~AdmWriter() noexcept {
    if (impl_ && impl_->state != Impl::State::finished) impl_->discard();
}

std::unique_ptr<AdmWriter> AdmWriter::create(const std::filesystem::path& path, AdmWriterDescription description) {
    validate(description);
    auto impl = std::make_unique<Impl>();
    impl->path = path;
    impl->description = std::move(description);
    impl->build_document();
    // The format chunk's 16-bit block alignment and 32-bit byte rate.
    const auto block_align = impl->tracks.size() * (bits(impl->description.sample_format) / 8);
    if (block_align > std::numeric_limits<std::uint16_t>::max() ||
        std::uint64_t{impl->description.sample_rate} * block_align > std::numeric_limits<std::uint32_t>::max())
        invalid("too many physical tracks for the sample rate and format");
    impl->temporary = temporary_beside(path);
    try {
        impl->bw64 = std::make_unique<bw64::Bw64Writer>(impl->temporary.string().c_str(),
            static_cast<std::uint16_t>(impl->tracks.size()), impl->description.sample_rate,
            bits(impl->description.sample_format), std::vector<std::shared_ptr<bw64::Chunk>>{impl->chna()});
    } catch (const std::runtime_error& error) {
        impl->discard();
        fail(AdmWriterErrorKind::io, impl->temporary.string() + ": " + error.what());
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
    // From here a failure leaves no file at the path and the writer closed.
    try {
        impl.bw64->setAxmlChunk(std::make_shared<bw64::AxmlChunk>(result.axml));
        impl.bw64->close();
        impl.bw64.reset();
        std::filesystem::rename(impl.temporary, impl.path);
    } catch (const std::filesystem::filesystem_error& error) {
        impl.state = Impl::State::failed;
        impl.discard();
        fail(AdmWriterErrorKind::io, error.what());
    } catch (const std::runtime_error& error) {
        impl.state = Impl::State::failed;
        impl.discard();
        fail(AdmWriterErrorKind::io, impl.temporary.string() + ": " + error.what());
    }
    impl.state = Impl::State::finished;
    return result;
}

} // namespace ooa
