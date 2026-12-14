// SPDX-License-Identifier: Apache-2.0
// Writes BW64 files with AdmWriter and reads them back with AdmReader: PCM,
// track identities, programmes and the object timeline must survive.
#include "ooa/adm_reader.hpp"
#include "ooa/adm_writer.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <locale>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace ooa;

void check(bool condition, const char* description, int line) {
    if (!condition) throw std::runtime_error("line " + std::to_string(line) + ": " + description);
}
#define CHECK(...) check(static_cast<bool>((__VA_ARGS__)), #__VA_ARGS__, __LINE__)

class TestDirectory {
public:
    TestDirectory() {
        auto base = std::filesystem::temp_directory_path();
        std::random_device random;
        do {
            path = base / ("ooa-adm-writer-" + std::to_string(random()));
        } while (!std::filesystem::create_directory(path));
    }
    ~TestDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    [[nodiscard]] std::size_t entries() const {
        return static_cast<std::size_t>(std::distance(std::filesystem::directory_iterator(path), {}));
    }
    std::filesystem::path path;
};

// A distinct signal per track on the integer grid of the word size, within
// +-(1 - 2^(1-bits)), so writing and reading reproduce it exactly.
float sample(std::size_t track, std::uint64_t index, unsigned bits) {
    const auto full = std::uint64_t{1} << (bits - 1);
    const auto step = (index * (2 * track + 3) * 7919 + track * 104729) % (2 * full - 1);
    return static_cast<float>(std::ldexp(static_cast<double>(step) - static_cast<double>(full - 1),
                                         -static_cast<int>(bits - 1)));
}

std::vector<float> source(std::size_t track, std::uint64_t begin, std::uint64_t count, unsigned bits) {
    std::vector<float> samples(count);
    for (std::uint64_t i = 0; i < count; ++i) samples[i] = sample(track, begin + i, bits);
    return samples;
}

void write_tracks(AdmWriter& writer, std::uint64_t begin, std::uint32_t count, unsigned bits) {
    std::vector<std::vector<float>> planes;
    std::vector<const float*> pointers;
    for (std::uint32_t t = 0; t < writer.channels(); ++t) planes.push_back(source(t, begin, count, bits));
    for (const auto& plane : planes) pointers.push_back(plane.data());
    writer.write(pointers.data(), count);
}

AdmWriterErrorKind rejects(const std::function<void()>& call) {
    try {
        call();
    } catch (const AdmWriterError& error) {
        return error.kind();
    }
    throw std::runtime_error("the writer accepted an invalid request");
}

// Reads the whole selected programme: one PCM plane per physical track.
struct ReadBack {
    std::shared_ptr<const AdmMetadata> metadata;
    std::map<std::uint32_t, std::vector<float>> tracks;
    std::vector<std::shared_ptr<const SceneFrame>> frames;
};

ReadBack read_back(const std::filesystem::path& path, AdmReaderOptions options = {}) {
    ReadBack result;
    auto reader = AdmReader::open(path, std::move(options));
    result.metadata = reader->metadata();
    std::map<SignalId, std::uint32_t> track_of;
    for (const auto& element : result.metadata->elements) {
        CHECK(element.physical_track.has_value());
        track_of[element.signal] = *element.physical_track;
    }
    while (auto frame = reader->read(4096)) {
        for (const auto& [signal, track] : track_of) {
            const auto* plane = frame->plane(signal);
            auto& samples = result.tracks[track];
            if (plane) {
                samples.insert(samples.end(), plane->samples.begin(), plane->samples.end());
            } else {
                samples.resize(samples.size() + frame->data().info.sample_count);
            }
        }
        result.frames.push_back(std::move(frame));
    }
    return result;
}

const AdmPolarRamp& ramp_at(const ReadBack& back, std::int64_t sample, SignalId signal) {
    const AdmPolarRamp* found{};
    for (const auto& frame : back.frames) {
        const auto& info = frame->data().info;
        const auto begin = static_cast<std::int64_t>(info.start_sample);
        if (sample < begin || sample >= begin + static_cast<std::int64_t>(info.sample_count)) continue;
        for (const auto& element : frame->data().elements) {
            const auto* object = std::get_if<MonoObject>(&element.content);
            if (!object || object->signal != signal) continue;
            found = &std::get<AdmPolarRamp>(object->initial);
            for (const auto& update : object->updates) {
                const auto& ramp = std::get<AdmPolarRamp>(update);
                if (ramp.begin_sample <= sample) found = &ramp;
            }
        }
    }
    CHECK(found != nullptr);
    return *found;
}

constexpr std::uint64_t block = 4800;

AdmWriterDescription scene(AdmWriterSampleFormat format) {
    AdmWriterObject point{.name = "Point", .blocks = {
        {.start = 0, .duration = block, .azimuth = 30, .elevation = 0},
        {.start = block, .duration = block, .azimuth = -30, .elevation = 10, .gain = .5,
         .jump_interpolation = 480},
        {.start = 2 * block, .duration = block, .azimuth = 0, .elevation = 0, .distance = .5},
    }};
    return {.sample_rate = 48000, .sample_format = format,
            .items = {std::move(point), AdmWriterBed{.name = "Bed", .layout = "0+2+0"}},
            .programmes = {{.name = "Mix", .items = {0, 1}}, {.name = "Bed only", .items = {1}}}};
}

void round_trip(AdmWriterSampleFormat format, unsigned bits) {
    TestDirectory directory;
    const auto path = directory.path / "scene.wav";
    const auto signal_bits = std::min(bits, 24u);
    std::ofstream(path) << "replaced";
    auto writer = AdmWriter::create(path, scene(format));
    CHECK(writer->channels() == 3 && writer->frames_written() == 0);
    // Uneven chunks, one larger than the writer's interleaving buffer.
    for (const std::uint32_t count : {1u, 4999u, 9000u, 400u}) write_tracks(*writer, writer->frames_written(), count, signal_bits);
    const auto frames = writer->frames_written();
    CHECK(frames == 3 * block);
    const auto result = writer->finish();
    writer.reset();
    CHECK(directory.entries() == 1);

    CHECK(result.frames == frames && result.programme_ids.size() == 2 && result.object_ids.size() == 2);
    CHECK(result.tracks.size() == 3);
    CHECK(result.tracks[0].item == 0 && !result.tracks[0].speaker_label);
    CHECK(result.tracks[1].item == 1 && result.tracks[1].speaker_label == "M+030");
    CHECK(result.tracks[2].item == 1 && result.tracks[2].speaker_label == "M-030");
    CHECK(result.tracks[1].pack_format_id == "AP_00010002" && result.tracks[1].channel_format_id == "AC_00010001");
    CHECK(result.tracks[2].channel_format_id == "AC_00010002");
    for (std::size_t t = 0; t < 3; ++t) CHECK(result.tracks[t].physical_track == t + 1);

    const auto catalogue = AdmReader::read_catalogue(path);
    CHECK(catalogue.sample_rate == 48000 && catalogue.channels == 3 && catalogue.bits_per_sample == bits);
    CHECK(catalogue.source_frames == frames && catalogue.programmes.size() == 2);
    CHECK(catalogue.default_programme == result.programme_ids[0]);
    CHECK(catalogue.programmes[0].name == "Mix" && catalogue.programmes[1].name == "Bed only");

    const auto mix = read_back(path);
    const auto& metadata = *mix.metadata;
    CHECK(metadata.bits_per_sample == bits && !metadata.floating_point && metadata.explicit_version == 2);
    CHECK(metadata.selected_programme == result.programme_ids[0]);
    CHECK(metadata.readable_frames == frames && metadata.declared_programme_frames == frames);
    CHECK(metadata.axml && *metadata.axml == result.axml);
    CHECK(metadata.elements.size() == 3);
    std::optional<SignalId> point;
    for (const auto& element : metadata.elements) {
        const auto& track = result.tracks.at(*element.physical_track - 1);
        CHECK(element.uid == track.uid && element.chna_row == track.physical_track - 1);
        CHECK(element.object_path.size() == 1 && element.object_path[0].id == result.object_ids[track.item]);
        CHECK(element.pack_path.back() == track.pack_format_id && element.channel_id == track.channel_format_id);
        if (track.item == 0) point = element.signal;
    }
    CHECK(point.has_value());
    for (std::uint32_t t = 1; t <= 3; ++t) CHECK(mix.tracks.at(t) == source(t - 1, 0, frames, signal_bits));

    // The bed keeps its common definitions identity.
    const auto& first = *mix.frames.front();
    std::vector<std::string> labels;
    for (const auto& element : first.data().elements) {
        if (const auto* speaker = std::get_if<AdmDirectSpeaker>(&element.content)) {
            CHECK(speaker->common_pack_id == "AP_00010002" && speaker->gain == 1.0);
            labels.insert(labels.end(), speaker->speaker_labels.begin(), speaker->speaker_labels.end());
        }
    }
    // The common definitions spell their labels as BS.2051 URNs.
    CHECK(labels == std::vector<std::string>{"urn:itu:bs:2051:0:speaker:M+030", "urn:itu:bs:2051:0:speaker:M-030"});

    // The object timeline: exact block times, jump, gain and distance.
    // The first block has no predecessor, so it holds its position.
    const auto& a = ramp_at(mix, 0, *point);
    CHECK(a.begin_sample == 0 && a.end_sample == 0 && a.last.azimuth == 30 && a.last.elevation == 0 && a.last.gain == 1.0);
    const auto& jump = ramp_at(mix, block, *point);
    CHECK(jump.begin_sample == block && jump.end_sample == block + 480);
    CHECK(jump.first.azimuth == 30 && jump.last.azimuth == -30 && jump.last.elevation == 10);
    CHECK(jump.last.gain == .5 && jump.begin_fraction.numerator == 0 && jump.end_fraction.numerator == 0);
    const auto& held = ramp_at(mix, block + 1000, *point);
    CHECK(&held == &jump);
    const auto& glide = ramp_at(mix, 2 * block, *point);
    CHECK(glide.begin_sample == 2 * block && glide.end_sample == 3 * block);
    CHECK(glide.first.azimuth == -30 && glide.first.gain == .5 && glide.last.azimuth == 0);
    CHECK(glide.last.distance == .5 && glide.last.gain == 1.0);

    // The second programme presents the bed alone.
    const auto bed = read_back(path, {.programme_id = result.programme_ids[1]});
    CHECK(bed.metadata->elements.size() == 2 && bed.metadata->declared_programme_frames == frames);
    CHECK(bed.tracks.size() == 2 && bed.tracks.at(2) == source(1, 0, frames, signal_bits));
    CHECK(bed.tracks.at(3) == source(2, 0, frames, signal_bits));

    // Seeking lands on the same PCM and ramp.
    auto reader = AdmReader::open(path);
    reader->seek(block + 100, 9);
    const auto frame = reader->read(10);
    CHECK(frame->data().info.start_sample == block + 100 && frame->data().info.epoch == 9);
    CHECK(frame->plane(*point)->samples == source(0, block + 100, 10, signal_bits));
}

// Blocks may leave gaps, and the PCM may run past the last block.
void gaps_and_tail() {
    TestDirectory directory;
    const auto path = directory.path / "gaps.wav";
    AdmWriterObject point{.name = "Gaps", .blocks = {
        {.start = 1000, .duration = 1000, .azimuth = 12.3456789, .elevation = -45.25, .gain = 1e-7},
        {.start = 3000, .duration = 1000, .azimuth = -90, .jump_interpolation = 0}}};
    auto writer = AdmWriter::create(path, {.items = {point}, .programmes = {{.name = "P", .items = {0}}}});
    write_tracks(*writer, 0, 5000, 24);
    const auto result = writer->finish();
    const auto back = read_back(path);
    CHECK(back.metadata->declared_programme_frames == 5000 && back.tracks.at(1).size() == 5000);
    CHECK(result.frames == 5000);
    // Outside its blocks the object is inactive and its track is not presented.
    auto expected = source(0, 0, 5000, 24);
    for (const auto [begin, end] : {std::pair{0, 1000}, std::pair{2000, 3000}, std::pair{4000, 5000}})
        std::fill(expected.begin() + begin, expected.begin() + end, 0.f);
    CHECK(back.tracks.at(1) == expected);
    const auto signal = back.metadata->elements.at(0).signal;
    const auto& first = ramp_at(back, 1000, signal);
    CHECK(first.begin_sample == 1000 && first.end_sample == 1000);
    // Positions pass through libadm as floats with six decimals; a small
    // gain is written in dB so that it keeps its relative precision.
    CHECK(first.last.azimuth == static_cast<double>(12.345679f) && first.last.elevation == -45.25);
    CHECK(std::abs(first.last.gain / 1e-7 - 1) < 1e-6);
    const auto& jump = ramp_at(back, 3000, signal);
    CHECK(jump.begin_sample == 3000 && jump.end_sample == 3000 && jump.last.azimuth == -90);
}

void clipping() {
    TestDirectory directory;
    const auto path = directory.path / "clip.wav";
    auto writer = AdmWriter::create(path, {.sample_format = AdmWriterSampleFormat::int16,
        .items = {AdmWriterBed{.name = "Mono", .layout = "0+1+0"}},
        .programmes = {{.name = R"(Mix & <"main">)", .items = {0}}}});
    const std::vector<float> input{1.f, -1.f, 1.5f, -1.5f, .5f, 1e30f};
    const float* planes[]{input.data()};
    writer->write(planes, static_cast<std::uint32_t>(input.size()));
    (void)writer->finish();
    const auto back = read_back(path);
    CHECK(back.metadata->programmes.at(0).name == R"(Mix & <"main">)"); // Escaped in the AXML.
    const float top = 32767.f / 32768.f;
    CHECK(back.tracks.at(1) == std::vector<float>{top, -1.f, top, -1.f, .5f, top});
}

void common_beds() {
    TestDirectory directory;
    struct Layout {
        const char* name;
        std::size_t channels;
    };
    constexpr Layout layouts[]{{"0+1+0", 1}, {"0+2+0", 2}, {"0+5+0", 6}, {"2+5+0", 8},
                               {"4+5+0", 10}, {"4+5+1", 11}, {"3+7+0", 12}, {"4+9+0", 14},
                               {"9+10+3", 24}, {"0+7+0", 8}, {"4+7+0", 12}};
    for (auto [layout, channels] : layouts) {
        const auto path = directory.path / (std::string(layout) + ".wav");
        auto writer = AdmWriter::create(path, {.items = {AdmWriterBed{"Bed", layout}}, .programmes = {{"P", {0}}}});
        CHECK(writer->channels() == channels);
        write_tracks(*writer, 0, 3, 24);
        const auto result = writer->finish();
        const auto back = read_back(path);
        CHECK(back.metadata->elements.size() == channels && back.frames.size() == 1);
        const auto& speakers = back.frames.front()->data().elements;
        CHECK(speakers.size() == channels);
        for (const auto& element : back.metadata->elements) {
            const auto track = element.physical_track.value();
            const auto& written = result.tracks.at(track - 1);
            CHECK(track == element.slot + 1 && element.chna_row == track - 1);
            CHECK(written.physical_track == track && written.uid == element.uid);
            CHECK(written.channel_format_id == element.channel_id && written.pack_format_id == element.pack_path.back());
            CHECK(back.tracks.at(track) == source(track - 1, 0, 3, 24));
            const auto speaker = std::find_if(speakers.begin(), speakers.end(),
                                              [&](const SceneElement& s) { return s.id == element.element; });
            CHECK(speaker != speakers.end());
            const auto& content = std::get<AdmDirectSpeaker>(speaker->content);
            CHECK(content.signal == element.signal);
            auto edge = AdmScreenEdge::none;
            if (std::string_view(layout) == "4+9+0" && track >= 13) {
                const bool left = track == 13;
                CHECK(written.speaker_label == (left ? "M+SC" : "M-SC"));
                CHECK(element.channel_id == (left ? "AC_00010024" : "AC_00010025"));
                edge = left ? AdmScreenEdge::left : AdmScreenEdge::right;
            }
            CHECK(content.screen_edge_lock.horizontal == edge && content.screen_edge_lock.vertical == AdmScreenEdge::none);
        }
    }
}

// Make both decimal points and grouped integers visibly different from ADM
// syntax even on machines without installed language packs.
struct CommaNumbers final : std::numpunct<char> {
    char do_decimal_point() const override { return ','; }
    char do_thousands_sep() const override { return '.'; }
    std::string do_grouping() const override { return "\2"; }
};

void localized_round_trip() {
    TestDirectory directory;
    const auto path = directory.path / "localized.wav";
    // 256.01 s needs more than single-precision seconds for five decimals.
    constexpr std::uint32_t jump = 25'601;
    AdmWriterObject point{"Point", {{.duration = 1, .azimuth = 12.375},
                                    {.start = 1, .duration = jump, .azimuth = 20.5, .gain = .5,
                                     .jump_interpolation = jump}}};
    AdmWriterDescription description{.sample_rate = 100, .items = {point}, .programmes = {{"", {0}}, {"", {0}}}};
    description.programmes[0].name = "00:00:00.5S48000";
    description.programmes[1].name = "\xe5\xa3\xb0\t\"&\r\n\xf0\x9f\x8e\xb5";
    {
        const std::locale host(std::locale::classic(), new CommaNumbers);
        struct Restore {
            std::locale original;
            ~Restore() { std::locale::global(original); }
        } restore{std::locale::global(host)};
        auto writer = AdmWriter::create(path, description);
        write_tracks(*writer, 0, jump + 1, 24);
        (void)writer->finish();
        CHECK(std::locale() == host);
    }
    const auto back = read_back(path);
    CHECK(back.metadata->programmes.at(0).name == description.programmes[0].name);
    CHECK(back.metadata->programmes.at(1).name == description.programmes[1].name);
    CHECK(back.metadata->declared_programme_frames == jump + 1);
    const auto signal = back.metadata->elements.at(0).signal;
    const auto& ramp = ramp_at(back, 1, signal);
    CHECK(ramp.begin_sample == 1 && ramp.end_sample == 1 + jump && ramp.end_fraction.numerator == 0);
    CHECK(ramp.first.azimuth == 12.375 && ramp.last.gain == .5);
}

std::string file_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

void replaced_temporary() {
    namespace fs = std::filesystem;
    for (bool finish : {false, true}) {
        TestDirectory directory;
        const auto path = directory.path / "mix.wav";
        auto writer = AdmWriter::create(path, scene(AdmWriterSampleFormat::int24));
        write_tracks(*writer, 0, 3 * block, 24);
        const auto temporary = fs::directory_iterator(directory.path)->path();
        std::ofstream(path) << "destination";
        std::error_code error;
        fs::rename(temporary, directory.path / "moved", error);
#ifdef _WIN32
        // The CRT's active output stream can deny rename until close.
        if (error.value() == 32 || error == std::errc::permission_denied) {
            writer.reset();
            CHECK(directory.entries() == 1 && file_bytes(path) == "destination");
            continue;
        }
#endif
        CHECK(!error);
        std::ofstream(temporary) << "replacement";
        if (finish) {
            CHECK(rejects([&] { (void)writer->finish(); }) == AdmWriterErrorKind::io);
            CHECK(rejects([&] { (void)writer->finish(); }) == AdmWriterErrorKind::invalid_state);
        }
        writer.reset();
        CHECK(file_bytes(temporary) == "replacement" && file_bytes(path) == "destination");
    }
}

void file_lifetime() {
    namespace fs = std::filesystem;
    TestDirectory first, other;
    const fs::path name(u8"mix-\u58f0-\U0001f3b5.wav");
    const auto path = first.path / name;
    const std::string original("sentinel\0pcm", 12);
    std::ofstream(path, std::ios::binary) << original;
    const auto description = scene(AdmWriterSampleFormat::int24);
    auto bad = path.native();
    bad.push_back(fs::path::value_type{});
    bad += fs::path("extra").native();
    CHECK(rejects([&] { (void)AdmWriter::create(fs::path(bad), description); }) == AdmWriterErrorKind::invalid_argument);
    CHECK(file_bytes(path) == original && first.entries() == 1);

    struct Restore {
        fs::path previous{fs::current_path()};
        ~Restore() { fs::current_path(previous); }
    } restore;
    fs::current_path(first.path);
    {
        auto writer = AdmWriter::create(name, description);
        write_tracks(*writer, 0, 10, 24);
        CHECK(rejects([&] { (void)writer->finish(); }) == AdmWriterErrorKind::invalid_state);
        CHECK(file_bytes(path) == original);
        fs::current_path(other.path);
    }
    CHECK(file_bytes(path) == original && first.entries() == 1 && other.entries() == 0);
    fs::current_path(first.path);
    auto writer = AdmWriter::create(name, description);
    fs::current_path(other.path);
    write_tracks(*writer, 0, 3 * block, 24);
    (void)writer->finish();
    CHECK(first.entries() == 1 && other.entries() == 0);
    CHECK(AdmReader::read_catalogue(path).source_frames == 3 * block);
}

void rejected_descriptions() {
    TestDirectory directory;
    const auto path = directory.path / "x.wav";
    const auto invalid = [&](auto change) {
        auto description = scene(AdmWriterSampleFormat::int24);
        change(description);
        CHECK(rejects([&] { (void)AdmWriter::create(path, description); }) == AdmWriterErrorKind::invalid_argument);
    };
    const auto point = [](AdmWriterDescription& d) -> AdmWriterObject& { return std::get<AdmWriterObject>(d.items[0]); };
    invalid([](auto& d) { d.sample_rate = 0; });
    invalid([](auto& d) { d.items.clear(); });
    invalid([](auto& d) { d.programmes.clear(); });
    invalid([](auto& d) { d.programmes[1].items = {}; });
    invalid([](auto& d) { d.programmes[1].items = {2}; });
    invalid([](auto& d) { d.programmes[1].items = {1, 1}; });
    invalid([](auto& d) { d.programmes[1].name.clear(); });
    invalid([](auto& d) { d.programmes[1].name = std::string("A\0B", 3); });
    invalid([](auto& d) { d.programmes[0].name = "\x01"; });
    invalid([](auto& d) { d.programmes[0].name = "\xef\xbf\xbe"; }); // U+FFFE.
    invalid([](auto& d) { std::get<AdmWriterBed>(d.items[1]).name = "\xc0\x80"; }); // Overlong.
    invalid([&](auto& d) { point(d).name = "\xf0\x9f"; }); // Truncated UTF-8.
    invalid([&](auto& d) { point(d).name = "\xed\xa0\x80"; }); // Surrogate.
    invalid([](auto& d) { d.programmes = {{.name = "Bed", .items = {1}}}; }); // The object is never presented.
    invalid([](auto& d) { std::get<AdmWriterBed>(d.items[1]).layout = "0+3+0"; });
    invalid([](auto& d) { std::get<AdmWriterBed>(d.items[1]).name.clear(); });
    invalid([&](auto& d) { point(d).blocks.clear(); });
    invalid([&](auto& d) { point(d).name.clear(); });
    invalid([&](auto& d) { point(d).blocks[0].duration = 0; });
    invalid([&](auto& d) { point(d).blocks[1].start = block - 1; });          // Overlap.
    invalid([&](auto& d) { std::swap(point(d).blocks[0], point(d).blocks[2]); });
    invalid([&](auto& d) { point(d).blocks[0].azimuth = 180.5; });
    invalid([&](auto& d) { point(d).blocks[0].elevation = -91; });
    invalid([&](auto& d) { point(d).blocks[0].distance = 1.5; });
    invalid([&](auto& d) { point(d).blocks[0].azimuth = std::nan(""); });
    invalid([&](auto& d) { point(d).blocks[0].gain = -1; });
    invalid([&](auto& d) { point(d).blocks[0].gain = INFINITY; });
    invalid([&](auto& d) { point(d).blocks[1].jump_interpolation = block + 1; });
    invalid([&](auto& d) { point(d).blocks[1].jump_interpolation = 1; }); // Not a whole 10 microseconds.
    invalid([&](auto& d) { point(d).blocks[2].start = std::numeric_limits<std::uint64_t>::max() - 1; });
    invalid([&](auto& d) { point(d).blocks[2].start = 360'000ull * 48000 - block; }); // Ends at 100 hours.
    CHECK(directory.entries() == 0);

    // 44.1 kHz: 441 samples are exactly 10 ms, 1 sample is not representable.
    auto description = scene(AdmWriterSampleFormat::int24);
    description.sample_rate = 44100;
    point(description).blocks[1].jump_interpolation = 441;
    (void)AdmWriter::create(path, description);
    CHECK(directory.entries() == 0);
}

// ADM clock times end before 100 hours. At 1 Hz that is 359999 frames.
void time_limit() {
    TestDirectory directory;
    const auto path = directory.path / "long.wav";
    auto writer = AdmWriter::create(path, {.sample_rate = 1, .sample_format = AdmWriterSampleFormat::int16,
        .items = {AdmWriterBed{.name = "Mono", .layout = "0+1+0"}}, .programmes = {{.name = "P", .items = {0}}}});
    const std::vector<float> silence(359'999);
    const float* planes[]{silence.data()};
    writer->write(planes, 359'998);
    CHECK(rejects([&] { writer->write(planes, 2); }) == AdmWriterErrorKind::invalid_argument);
    writer->write(planes, 1);
    CHECK(rejects([&] { writer->write(planes, 1); }) == AdmWriterErrorKind::invalid_argument);
    const auto result = writer->finish();
    CHECK(result.axml.find(R"(end="99:59:59.0S1")") != std::string::npos);
    const auto metadata = AdmReader::open(path)->metadata();
    CHECK(metadata->declared_programme_frames == 359'999 && metadata->readable_frames == 359'999);
}

void writer_states() {
    TestDirectory directory;
    const auto path = directory.path / "s.wav";
    {
        auto writer = AdmWriter::create(path, scene(AdmWriterSampleFormat::int24));
        write_tracks(*writer, 0, 100, 24);
        CHECK(directory.entries() == 1 && !std::filesystem::exists(path));
    }
    CHECK(directory.entries() == 0); // An abandoned writer leaves nothing behind.

    auto writer = AdmWriter::create(path, scene(AdmWriterSampleFormat::int24));
    std::vector<float> plane(10, .25f);
    const float* good[]{plane.data(), plane.data(), plane.data()};
    CHECK(rejects([&] { writer->write(nullptr, 10); }) == AdmWriterErrorKind::invalid_argument);
    const float* missing[]{plane.data(), nullptr, plane.data()};
    CHECK(rejects([&] { writer->write(missing, 10); }) == AdmWriterErrorKind::invalid_argument);
    plane[9] = std::nanf("");
    CHECK(rejects([&] { writer->write(good, 10); }) == AdmWriterErrorKind::invalid_argument);
    CHECK(writer->frames_written() == 0);
    plane[9] = .25f;
    writer->write(good, 0);
    write_tracks(*writer, 0, 3 * block - 1, 24);
    // The last block ends one frame later: finish refuses and stays usable.
    CHECK(rejects([&] { (void)writer->finish(); }) == AdmWriterErrorKind::invalid_state);
    CHECK(!std::filesystem::exists(path));
    write_tracks(*writer, 3 * block - 1, 1, 24);
    (void)writer->finish();
    CHECK(rejects([&] { writer->write(good, 1); }) == AdmWriterErrorKind::invalid_state);
    CHECK(rejects([&] { (void)writer->finish(); }) == AdmWriterErrorKind::invalid_state);
    writer.reset();
    CHECK(AdmReader::read_catalogue(path).source_frames == 3 * block);

    CHECK(rejects([&] {
        (void)AdmWriter::create(directory.path / "missing" / "x.wav", scene(AdmWriterSampleFormat::int24));
    }) == AdmWriterErrorKind::io);
}

} // namespace

int main() {
    try {
        round_trip(AdmWriterSampleFormat::int16, 16);
        round_trip(AdmWriterSampleFormat::int24, 24);
        round_trip(AdmWriterSampleFormat::int32, 32);
        gaps_and_tail();
        clipping();
        common_beds();
        localized_round_trip();
        file_lifetime();
        replaced_temporary();
        rejected_descriptions();
        time_limit();
        writer_states();
    } catch (const AdmReaderError& error) {
        std::cerr << error.what() << '\n';
        return 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
