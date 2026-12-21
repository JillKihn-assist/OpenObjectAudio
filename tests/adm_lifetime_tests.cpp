// SPDX-License-Identifier: Apache-2.0
// Long-stream lifetime of the ADM reader and the scene renderer through ooa.h.
// A generated BW64 file, served through read_at, carries a point object moving
// through 16 blocks over a stereo DirectSpeakers bed, with a second programme
// holding the bed alone. One process reads it again and again: in several
// frame sizes, across seeks, through an injected read error, switching
// programmes, and with frames held past their reader. Every signal sample must
// equal its PCM word, and every rendered sample must repeat bit for bit
// wherever the same scene time is read again.
#include <ooa/ooa.h>

#include "lifetime_support.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {
using lifetime::Digest;
using lifetime::view;

constexpr std::uint32_t rate = 48000, unit_samples = 1536, tracks = 3, blocks = 16, window = 256;
constexpr std::uint32_t max_read = 4096, max_channels = 10;
constexpr std::uint64_t data_offset = 80;
ooa_api_v1 api{};

// Tracks 0 and 1 are silent in the opening window so track 2 plays alone.
std::int16_t word(unsigned track, std::uint64_t t) {
    if (track < 2 && t < window) return 0;
    const auto mixed = static_cast<std::uint32_t>(t * 2654435761u + (track + 1) * 0x9e3779b9u);
    return static_cast<std::int16_t>(static_cast<int>(mixed >> 18) - 8192);
}

float sample(unsigned track, std::uint64_t t) { return static_cast<float>(word(track, t)) / 32768.0f; }

void put(std::string& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) bytes.push_back(static_cast<char>(value >> (8 * i)));
}

std::string chunk(std::string_view tag, std::string_view payload) {
    std::string bytes(tag);
    put(bytes, payload.size(), 4);
    bytes.append(payload);
    if (payload.size() % 2 != 0) bytes.push_back('\0');
    return bytes;
}

std::string row(unsigned track, std::string_view uid, std::string_view channel, std::string_view pack) {
    std::string bytes;
    put(bytes, track, 2);
    return bytes.append(uid).append(channel).append("_00").append(pack).append(1, '\0');
}

// BS.2076 time with a sample-exact fraction.
std::string time_code(std::uint64_t samples) {
    const auto seconds = samples / rate;
    char text[40];
    std::snprintf(text, sizeof(text), "%02u:%02u:%02u.%05uS48000", static_cast<unsigned>(seconds / 3600),
                  static_cast<unsigned>(seconds / 60 % 60), static_cast<unsigned>(seconds % 60),
                  static_cast<unsigned>(samples % rate));
    return text;
}

// Block 0 holds at M+030. Later blocks ramp from the preceding position.
struct Direction {
    int azimuth, elevation;
};
Direction direction(unsigned k) { return {static_cast<int>((180 + k * 97) % 300) - 150, static_cast<int>(k % 4) * 10}; }

std::string scene_xml(std::uint64_t block_samples) {
    std::string blocks_xml;
    for (unsigned k = 0; k < blocks; ++k) {
        char id[32];
        std::snprintf(id, sizeof(id), "AB_00031001_%08x", k + 1);
        const auto [azimuth, elevation] = direction(k);
        blocks_xml += std::string("<audioBlockFormat audioBlockFormatID=\"") + id + "\" rtime=\"" +
                      time_code(k * block_samples) + "\" duration=\"" + time_code(block_samples) + "\">" +
                      "<position coordinate=\"azimuth\">" + std::to_string(azimuth) + "</position>" +
                      "<position coordinate=\"elevation\">" + std::to_string(elevation) + "</position>" +
                      "</audioBlockFormat>\n";
    }
    return R"(<audioFormatExtended version="ITU-R_BS.2076-2">
<audioProgramme audioProgrammeID="APR_1001" audioProgrammeName="Point over bed" start="00:00:00.00000">
  <audioContentIDRef>ACO_1001</audioContentIDRef><audioContentIDRef>ACO_1002</audioContentIDRef>
</audioProgramme>
<audioProgramme audioProgrammeID="APR_1002" audioProgrammeName="Bed" start="00:00:00.00000">
  <audioContentIDRef>ACO_1002</audioContentIDRef>
</audioProgramme>
<audioContent audioContentID="ACO_1001" audioContentName="Point"><audioObjectIDRef>AO_1001</audioObjectIDRef></audioContent>
<audioContent audioContentID="ACO_1002" audioContentName="Bed"><audioObjectIDRef>AO_1002</audioObjectIDRef></audioContent>
<audioObject audioObjectID="AO_1001" audioObjectName="Point">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000003</audioTrackUIDRef>
</audioObject>
<audioObject audioObjectID="AO_1002" audioObjectName="Bed">
  <audioPackFormatIDRef>AP_00011001</audioPackFormatIDRef>
  <audioTrackUIDRef>ATU_00000001</audioTrackUIDRef><audioTrackUIDRef>ATU_00000002</audioTrackUIDRef>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Point">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Point">
)" + blocks_xml +
           R"(</audioChannelFormat>
<audioPackFormat audioPackFormatID="AP_00011001" audioPackFormatName="Bed">
  <audioChannelFormatIDRef>AC_00011001</audioChannelFormatIDRef>
  <audioChannelFormatIDRef>AC_00011002</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00011001" audioChannelFormatName="Bed Left">
  <audioBlockFormat audioBlockFormatID="AB_00011001_00000001">
    <speakerLabel>M+030</speakerLabel><position coordinate="azimuth">30</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
</audioChannelFormat>
<audioChannelFormat audioChannelFormatID="AC_00011002" audioChannelFormatName="Bed Right">
  <audioBlockFormat audioBlockFormatID="AB_00011002_00000001">
    <speakerLabel>M-030</speakerLabel><position coordinate="azimuth">-30</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)";
}

// The file never exists as a whole: PCM bytes are computed on each read.
struct Source {
    std::uint64_t frames{};
    std::string header, trailer;
    std::uint64_t fail_at{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t failures{};
    std::uint64_t requested_pcm{}, largest_pcm_request{};

    std::uint64_t pcm_bytes() const { return frames * tracks * 2; }
    std::uint64_t size() const { return header.size() + pcm_bytes() + trailer.size(); }

    void copy(std::uint64_t offset, std::uint8_t* dst, std::uint64_t size) const {
        for (std::uint64_t i = 0; i < size; ++i) {
            auto at = offset + i;
            if (at < header.size()) {
                dst[i] = static_cast<std::uint8_t>(header[at]);
                continue;
            }
            at -= header.size();
            if (at < pcm_bytes()) {
                const auto value = static_cast<std::uint16_t>(word(static_cast<unsigned>(at % (2 * tracks) / 2),
                                                                   at / (2 * tracks)));
                dst[i] = static_cast<std::uint8_t>(at % 2 ? value >> 8 : value);
                continue;
            }
            dst[i] = static_cast<std::uint8_t>(trailer[at - pcm_bytes()]);
        }
    }
};

ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* dst, uint64_t size) {
    auto& source = *static_cast<Source*>(context);
    if (offset > source.size() || size > source.size() - offset) return OOA_IO_ERROR;
    const auto begin = std::max(data_offset, offset);
    const auto end = std::min(data_offset + source.pcm_bytes(), offset + size);
    if (begin < end) {
        source.requested_pcm += end - begin;
        source.largest_pcm_request = std::max(source.largest_pcm_request, end - begin);
    }
    if (source.fail_at >= offset && source.fail_at - offset < size) {
        ++source.failures;
        return OOA_IO_ERROR;
    }
    source.copy(offset, dst, size);
    return OOA_OK;
}

Source make_source(std::uint64_t frames) {
    Source source;
    source.frames = frames;
    std::string chna;
    put(chna, tracks, 2);
    put(chna, tracks, 2);
    chna += row(1, "ATU_00000001", "AC_00011001", "AP_00011001") + row(2, "ATU_00000002", "AC_00011002", "AP_00011001") +
            row(3, "ATU_00000003", "AC_00031001", "AP_00031001");
    source.trailer = chunk("chna", chna) + chunk("axml", scene_xml(frames / blocks));

    std::string fmt;
    put(fmt, 1, 2); // PCM
    put(fmt, tracks, 2);
    put(fmt, rate, 4);
    put(fmt, rate * tracks * 2, 4);
    put(fmt, tracks * 2, 2);
    put(fmt, 16, 2);
    const auto fmt_chunk = chunk("fmt ", fmt);

    constexpr std::uint32_t sentinel = std::numeric_limits<std::uint32_t>::max();
    std::string ds64;
    put(ds64, 4 + 36 + fmt_chunk.size() + 8 + source.pcm_bytes() + source.trailer.size(), 8);
    put(ds64, source.pcm_bytes(), 8);
    put(ds64, frames, 8);
    put(ds64, 0, 4);
    source.header = "BW64";
    put(source.header, sentinel, 4);
    source.header += "WAVE" + chunk("ds64", ds64) + fmt_chunk + "data";
    put(source.header, sentinel, 4);
    CHECK(source.header.size() == data_offset);
    return source;
}

using Reader = std::unique_ptr<ooa_adm_reader, decltype(api.adm_reader_destroy)>;
using Frame = std::unique_ptr<const ooa_frame, decltype(api.frame_release)>;
using Renderer = std::unique_ptr<ooa_renderer, decltype(api.renderer_destroy)>;

enum class Programme { point_over_bed, bed };

struct Opened {
    Reader reader{nullptr, api.adm_reader_destroy};
    std::map<std::uint64_t, unsigned> track_of_signal;
    Programme programme{};
};

Opened open(Source& source, Programme programme, std::uint64_t epoch, const ooa_adm_limits* limits = nullptr) {
    auto input = view<ooa_adm_input>();
    input.context = &source;
    input.read_at = read_at;
    input.byte_count = source.size();
    auto config = view<ooa_adm_config>();
    const char* id = programme == Programme::bed ? "APR_1002" : "APR_1001";
    config.programme_id = id;
    config.epoch = epoch;
    config.limits = limits;
    auto diagnostic = view<ooa_adm_diagnostic>();
    ooa_adm_reader* raw{};
    CHECK(api.adm_reader_open(&input, &config, &raw, &diagnostic) == OOA_OK && raw);
    Opened result;
    result.reader.reset(raw);
    result.programme = programme;

    ooa_adm_metadata* metadata{};
    CHECK(api.adm_reader_metadata(raw, &metadata) == OOA_OK && metadata);
    const std::unique_ptr<ooa_adm_metadata, decltype(api.adm_metadata_release)> owned{metadata,
                                                                                    api.adm_metadata_release};
    auto info = view<ooa_adm_metadata_view>();
    CHECK(api.adm_metadata_info(metadata, &info) == OOA_OK);
    const std::uint64_t elements = programme == Programme::bed ? 2 : 3;
    CHECK(info.sample_rate == rate && info.channels == tracks && info.bits_per_sample == 16);
    CHECK(info.source_frames == source.frames && info.readable_frames == source.frames);
    CHECK(info.programme_count == 2 && info.element_count == elements);
    CHECK(info.selected_programme && std::string_view(info.selected_programme) == id);
    for (std::uint64_t i = 0; i < elements; ++i) {
        auto binding = view<ooa_adm_binding_view>();
        CHECK(api.adm_binding(metadata, i, &binding) == OOA_OK);
        CHECK(binding.physical_track_known && binding.physical_track >= 1 && binding.physical_track <= tracks);
        CHECK(result.track_of_signal.emplace(binding.signal_id, binding.physical_track - 1).second);
    }
    if (programme == Programme::bed)
        for (const auto& [signal, track] : result.track_of_signal) CHECK(track < 2);
    return result;
}

std::uint64_t position(const Opened& opened) {
    std::uint64_t sample{};
    CHECK(api.adm_reader_position(opened.reader.get(), &sample) == OOA_OK);
    return sample;
}

void seek(const Opened& opened, std::uint64_t sample, std::uint64_t epoch) {
    auto diagnostic = view<ooa_adm_diagnostic>();
    CHECK(api.adm_reader_seek(opened.reader.get(), sample, epoch, &diagnostic) == OOA_OK);
    CHECK(position(opened) == sample);
}

struct Layout {
    std::uint32_t preset, channels;
};
constexpr std::array layouts{Layout{OOA_STEREO, 2}, Layout{OOA_5_1, 6}, Layout{OOA_5_1_2_TOP_SIDE, 8},
                             Layout{OOA_5_1_4, 10}};

struct Output {
    Renderer renderer{nullptr, api.renderer_destroy};
    std::array<std::uint32_t, max_channels> roles{};
    // On the heap: a few sets of outputs would overflow a 1 MB default stack.
    std::vector<std::array<float, max_read>> pcm = std::vector<std::array<float, max_read>>(max_channels);
};
using Outputs = std::array<Output, layouts.size()>;

void prepare(Outputs& outputs, std::uint64_t epoch) {
    for (std::size_t i = 0; i < layouts.size(); ++i) {
        auto& output = outputs[i];
        if (output.renderer) {
            CHECK(api.renderer_reset(output.renderer.get(), epoch) == OOA_OK);
            continue;
        }
        auto config = view<ooa_render_config>();
        config.profile = OOA_SCENE_PROFILE;
        config.sample_rate = rate;
        config.epoch = epoch;
        config.layout = layouts[i].preset;
        ooa_renderer* raw{};
        CHECK(api.renderer_create(&config, &raw) == OOA_OK && raw);
        output.renderer.reset(raw);
        for (std::uint32_t ch = 0; ch < layouts[i].channels; ++ch) {
            auto speaker = view<ooa_speaker_view>();
            CHECK(api.renderer_speaker(raw, ch, &speaker) == OOA_OK);
            output.roles[ch] = speaker.speaker.role;
        }
        CHECK(output.roles[0] == OOA_FRONT_LEFT && output.roles[1] == OOA_FRONT_RIGHT);
    }
}

void release(Outputs& outputs) {
    for (auto& output : outputs) {
        auto result = view<ooa_render_result>();
        CHECK(api.renderer_drain(output.renderer.get(), &result) == OOA_END && result.output_frames == 0);
        output.renderer.reset();
    }
}

// What the bed alone puts on a channel.
float bed_sample(std::uint32_t role, std::uint64_t t) {
    return role == OOA_FRONT_LEFT ? sample(0, t) : role == OOA_FRONT_RIGHT ? sample(1, t) : 0.0f;
}

// One frame's signals by track and its rendering in every layout.
struct Block {
    std::uint64_t start{};
    std::uint32_t count{};
    std::uint64_t epoch{};
    Programme programme{};
    std::vector<std::array<float, max_read>> signals = std::vector<std::array<float, max_read>>(tracks);
    std::array<bool, tracks> present{};
    const Outputs* outputs{};
};

void read_signals(const ooa_frame* frame, const Opened& opened, Block& block) {
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(frame, &info) == OOA_OK);
    const std::uint32_t expected = opened.programme == Programme::bed ? 2 : 3;
    CHECK(info.profile == OOA_SCENE_PROFILE && info.sample_rate == rate && info.epoch == block.epoch);
    CHECK(info.start_sample == static_cast<std::int64_t>(block.start) && info.sample_count == block.count);
    CHECK(info.signal_count == expected && info.element_count == expected);
    CHECK(info.delay_samples == 0 && info.tail_samples == 0);
    block.present = {};
    for (std::uint32_t i = 0; i < info.signal_count; ++i) {
        auto signal = view<ooa_signal_view>();
        CHECK(api.frame_signal(frame, i, &signal) == OOA_OK);
        CHECK(signal.sample_count == block.count && signal.sample_stride > 0);
        const auto track = opened.track_of_signal.at(signal.signal_id);
        CHECK(!block.present[track]);
        block.present[track] = true;
        for (std::uint32_t n = 0; n < block.count; ++n) {
            const float value = signal.samples[std::size_t{n} * signal.sample_stride];
            CHECK(value == sample(track, block.start + n));
            block.signals[track][n] = value;
        }
    }
}

void render(const ooa_frame* frame, Outputs& outputs, const Block& block, bool retry = false) {
    for (std::size_t i = 0; i < layouts.size(); ++i) {
        auto& output = outputs[i];
        std::array<float*, max_channels> planes{};
        for (std::uint32_t ch = 0; ch < layouts[i].channels; ++ch) {
            planes[ch] = output.pcm[ch].data();
            std::fill_n(planes[ch], block.count, std::numeric_limits<float>::quiet_NaN());
        }
        const ooa_audio_buffer buffer{sizeof(ooa_audio_buffer), layouts[i].channels, max_read, planes.data(), nullptr};
        if (retry) lifetime::short_output(api, output.renderer.get(), frame, buffer, block.count);
        auto result = view<ooa_render_result>();
        const auto status = api.renderer_process(output.renderer.get(), frame, &buffer, &result);
        if (status != OOA_OK) {
            auto diagnostic = view<ooa_diagnostic>();
            api.renderer_diagnostic(output.renderer.get(), &diagnostic);
            throw std::runtime_error("renderer_process " + std::to_string(status) + " on layout " +
                                     std::to_string(layouts[i].channels) + " at sample " +
                                     std::to_string(block.start) + "+" + std::to_string(block.count) + " epoch " +
                                     std::to_string(block.epoch) + ": " +
                                     (diagnostic.message ? diagnostic.message : "no message"));
        }
        CHECK(result.required_frames == block.count && result.committed_frames == block.count &&
              result.output_frames == block.count && result.epoch == block.epoch && result.delay_samples == 0 &&
              result.start_sample == static_cast<std::int64_t>(block.start));
        for (std::uint32_t ch = 0; ch < layouts[i].channels; ++ch) {
            for (std::uint32_t n = 0; n < block.count; ++n) {
                const auto t = block.start + n;
                const float value = output.pcm[ch][n];
                CHECK(std::isfinite(value));
                if (block.programme == Programme::bed) {
                    CHECK(value == bed_sample(output.roles[ch], t));
                } else if (t < window) {
                    const float expected = output.roles[ch] == OOA_FRONT_LEFT ? sample(2, t) : 0.0f;
                    CHECK(std::abs(value - expected) < 1e-6f);
                }
            }
        }
    }
}

// Reads one frame of at most max_frames samples, checks and renders it, and
// returns OK; END at the end of the readable samples, or a read failure with
// no frame and the position unchanged.
template<class Visit>
ooa_status try_step(const Opened& opened, Outputs& outputs, std::uint32_t max_frames, std::uint64_t epoch,
                    Block& block, Visit&& visit, Frame* keep = nullptr, ooa_adm_diagnostic* diagnostic = nullptr) {
    const auto before = position(opened);
    ooa_frame* raw{};
    const auto status = api.adm_reader_read(opened.reader.get(), max_frames, &raw, diagnostic);
    if (status != OOA_OK) {
        CHECK(!raw && position(opened) == before);
        return status;
    }
    CHECK(raw);
    Frame frame{raw, api.frame_release};
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(raw, &info) == OOA_OK);
    block.start = before;
    block.count = info.sample_count;
    block.epoch = epoch;
    block.programme = opened.programme;
    CHECK(block.count > 0 && block.count <= max_frames && position(opened) == before + block.count);
    read_signals(raw, opened, block);
    render(raw, outputs, block);
    block.outputs = &outputs;
    visit(block);
    if (keep) *keep = std::move(frame);
    return OOA_OK;
}

// try_step where the source does not fail; false at the end.
template<class Visit>
bool step(const Opened& opened, Outputs& outputs, std::uint32_t max_frames, std::uint64_t epoch, Block& block,
          Visit&& visit, Frame* keep = nullptr) {
    const auto status = try_step(opened, outputs, max_frames, epoch, block, visit, keep);
    CHECK(status == OOA_OK || status == OOA_END);
    return status == OOA_OK;
}

// Every sample of each track and output channel, in time order, whatever the
// frame sizes.
struct StreamDigest {
    std::array<Digest, tracks> signals;
    std::array<std::array<Digest, max_channels>, layouts.size()> outputs;
    std::uint64_t samples{};
    bool operator==(const StreamDigest&) const = default;

    void add(const Block& block) {
        for (unsigned t = 0; t < tracks; ++t)
            for (std::uint32_t n = 0; n < block.count; ++n) signals[t].add_sample(block.signals[t][n]);
        for (std::size_t i = 0; i < layouts.size(); ++i)
            for (std::uint32_t ch = 0; ch < layouts[i].channels; ++ch)
                for (std::uint32_t n = 0; n < block.count; ++n)
                    outputs[i][ch].add_sample((*block.outputs)[i].pcm[ch][n]);
        samples += block.count;
    }
};

// The rendered samples of one stretch of the point-over-bed programme.
struct Capture {
    std::uint64_t start{};
    std::uint32_t length{};
    std::array<std::array<std::vector<float>, max_channels>, layouts.size()> outputs;
    std::vector<bool> filled;

    Capture(std::uint64_t at, std::uint32_t samples) : start(at), length(samples), filled(samples) {
        for (std::size_t i = 0; i < layouts.size(); ++i)
            for (std::uint32_t ch = 0; ch < layouts[i].channels; ++ch) outputs[i][ch].assign(samples, 0.0f);
    }

    template<class Each>
    void overlap(const Block& block, Each&& each) const {
        const auto begin = std::max(start, block.start), end = std::min(start + length, block.start + block.count);
        for (auto t = begin; t < end; ++t) each(static_cast<std::uint32_t>(t - start), static_cast<std::uint32_t>(t - block.start));
    }
    void record(const Block& block) {
        overlap(block, [&](std::uint32_t at, std::uint32_t n) {
            for (std::size_t i = 0; i < layouts.size(); ++i)
                for (std::uint32_t ch = 0; ch < layouts[i].channels; ++ch)
                    outputs[i][ch][at] = (*block.outputs)[i].pcm[ch][n];
            filled[at] = true;
        });
    }
    std::uint32_t compare(const Block& block) const {
        std::uint32_t matched = 0;
        overlap(block, [&](std::uint32_t at, std::uint32_t n) {
            for (std::size_t i = 0; i < layouts.size(); ++i)
                for (std::uint32_t ch = 0; ch < layouts[i].channels; ++ch)
                    CHECK(outputs[i][ch][at] == (*block.outputs)[i].pcm[ch][n]);
            ++matched;
        });
        return matched;
    }
    bool complete() const { return std::all_of(filled.begin(), filled.end(), [](bool b) { return b; }); }
};

// A frame kept beyond its reader and its renderers, with what it rendered to.
struct Held {
    Frame frame{nullptr, api.frame_release};
    Capture rendered{0, 0};
};

// Cancel a reader mid-programme after recovering from an I/O failure at
// the last byte of a budget-limited read. The window spans two ADM blocks.
void cancel_reader(Source& source, const Capture& capture) {
    constexpr std::uint32_t capacity = 64;
    constexpr auto encoded = tracks * sizeof(std::int16_t);
    // Encoded and interleaved PCM plus two copies of every plane, including
    // the optional silent track reserved by the reader.
    constexpr auto per_sample = encoded + (tracks + 2 * (tracks + 1)) * sizeof(float);
    auto limits = view<ooa_adm_limits>();
    limits.max_pcm_bytes_per_read = capacity * per_sample;
    lifetime::cancellation_cycles(capacity, [&] {
        source.requested_pcm = source.largest_pcm_request = 0;
        auto opened = open(source, Programme::point_over_bed, 1, &limits);
        seek(opened, capture.start, 2);
        CHECK(source.requested_pcm == 0);
        source.fail_at = data_offset + (capture.start + capacity) * encoded - 1;
        auto diagnostic = view<ooa_adm_diagnostic>();
        ooa_frame* raw{};
        CHECK(api.adm_reader_read(opened.reader.get(), max_read, &raw, &diagnostic) == OOA_IO_ERROR && !raw);
        CHECK(diagnostic.byte_known && diagnostic.byte_offset == data_offset + capture.start * encoded);
        CHECK(position(opened) == capture.start && source.requested_pcm == capacity * encoded);
        source.fail_at = std::numeric_limits<std::uint64_t>::max();
        seek(opened, capture.start, 3);
        Outputs outputs;
        prepare(outputs, 3);
        Block block;
        std::uint32_t left = capture.length;
        while (left) {
            CHECK(step(opened, outputs, left, 3, block, [&](const Block& b) {
                CHECK(b.count <= capacity && capture.compare(b) == b.count);
                left -= b.count;
            }));
        }
        CHECK(source.largest_pcm_request <= capacity * encoded);
        CHECK(source.requested_pcm == (capacity + capture.length) * encoded);
    });
}

// Reads [sample, sample + length) after a seek and compares it with a capture.
void replay(const Opened& opened, Outputs& outputs, const Capture& capture, std::uint32_t read_size,
            std::uint64_t epoch) {
    seek(opened, capture.start, epoch);
    prepare(outputs, epoch);
    std::uint32_t matched = 0;
    Block block;
    while (matched < capture.length) {
        const auto left = static_cast<std::uint32_t>(capture.start + capture.length - position(opened));
        CHECK(step(opened, outputs, std::min(read_size, left), epoch, block,
                   [&](const Block& b) { matched += capture.compare(b); }));
    }
    CHECK(position(opened) == capture.start + capture.length);
}

void checkpoint(bool measure, std::string_view phase, std::uint32_t cycle, std::uint64_t sample) {
    if (measure) lifetime::checkpoint(phase, cycle, "sample", sample);
}

// Steady-state checkpoints at the first quarter boundaries a cycle crosses.
struct Progress {
    bool measure;
    std::uint32_t cycle;
    std::uint64_t frames;
    unsigned next{1};
    void operator()(std::uint64_t at) {
        while (next <= 4 && at >= frames / 4 * next) checkpoint(measure, "steady", cycle, frames / 4 * next++);
    }
};
} // namespace

int main(int argc, char** argv) try {
    if (argc > 2) throw std::runtime_error("usage: ooa_adm_lifetime_tests [UNITS_PER_CYCLE]");
    const bool measure = argc == 2;
    // Units of 1536 samples; the frame count must split into 16 equal blocks
    // of at least two windows each.
    const std::uint32_t count = measure ? lifetime::parse_count(argv[1], 48) : 48;
    const std::uint64_t frames = std::uint64_t{count} * unit_samples, block_samples = frames / blocks;
    CHECK(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    auto source = make_source(frames);
    checkpoint(measure, "baseline", 0, 0);

    // The stretches compared after seeks and programme changes: the start, a
    // block boundary, one crossing a boundary, two inside blocks and the end.
    std::vector<Capture> captures;
    for (const auto at : {std::uint64_t{0}, 5 * block_samples, 7 * block_samples - 100, frames / 3 + 37,
                          frames / 4 * 3 + 11, frames - window})
        captures.emplace_back(at, window);
    std::array<Held, 2> held;
    const std::array<std::uint64_t, 2> held_at{frames / 4, frames - 1};

    // Cycle 1: one pass in 1536-sample reads records the reference.
    Outputs outputs;
    prepare(outputs, 1);
    auto a = open(source, Programme::point_over_bed, 1);
    StreamDigest reference;
    {
        Block block;
        Progress progress{measure, 1, frames};
        for (;;) {
            Frame keep{nullptr, api.frame_release};
            const auto before = position(a);
            const auto more = step(a, outputs, unit_samples, 1, block, [&](const Block& b) {
                // Frames end at block boundaries.
                CHECK(b.start / block_samples == (b.start + b.count - 1) / block_samples);
                reference.add(b);
                for (auto& capture : captures) capture.record(b);
            }, &keep);
            if (!more) break;
            for (std::size_t h = 0; h < held.size(); ++h) {
                if (held_at[h] >= before && held_at[h] < before + block.count) {
                    held[h].rendered = Capture(block.start, block.count);
                    held[h].rendered.record(block);
                    held[h].frame = std::move(keep);
                }
            }
            progress(position(a));
        }
        ooa_frame* raw{};
        CHECK(api.adm_reader_read(a.reader.get(), unit_samples, &raw, nullptr) == OOA_END && !raw);
        CHECK(reference.samples == frames && position(a) == frames);
        for (const auto& capture : captures) CHECK(capture.complete());
        for (const auto& h : held) CHECK(h.frame && h.rendered.complete());
    }

    // Cycle 2: the same reader from the start in 997-sample reads; a read
    // error halfway leaves the position, a seek past the end is refused, and
    // seeking to the current position with a new epoch resumes.
    {
        seek(a, 0, 2);
        prepare(outputs, 2);
        const std::uint64_t failing_frame = frames / 2 + 123;
        source.fail_at = data_offset + failing_frame * tracks * 2 + 3;
        StreamDigest digest;
        Block block;
        Progress progress{measure, 2, frames};
        std::uint64_t epoch = 2;
        unsigned errors = 0;
        for (;;) {
            const auto before = position(a);
            auto diagnostic = view<ooa_adm_diagnostic>();
            const auto status =
                try_step(a, outputs, 997, epoch, block, [&](const Block& b) { digest.add(b); }, nullptr, &diagnostic);
            if (status == OOA_END) break;
            if (status == OOA_OK) {
                progress(position(a));
                continue;
            }
            CHECK(status == OOA_IO_ERROR && errors == 0);
            CHECK(diagnostic.status == OOA_IO_ERROR && diagnostic.byte_known);
            CHECK(diagnostic.byte_offset >= data_offset + before * tracks * 2 && diagnostic.byte_offset <= source.fail_at);
            CHECK(before <= failing_frame && failing_frame < before + 997);
            // The failure repeats while the source fails.
            ooa_frame* raw{};
            CHECK(api.adm_reader_read(a.reader.get(), 997, &raw, nullptr) == OOA_IO_ERROR && !raw);
            CHECK(position(a) == before);
            source.fail_at = std::numeric_limits<std::uint64_t>::max();
            CHECK(api.adm_reader_seek(a.reader.get(), frames + 1, 99, &diagnostic) == OOA_INVALID_ARGUMENT);
            CHECK(diagnostic.status == OOA_INVALID_ARGUMENT && diagnostic.stage == OOA_ADM_STAGE_READER);
            CHECK(position(a) == before);
            epoch = 3;
            seek(a, before, epoch);
            prepare(outputs, epoch);
            ++errors;
        }
        // The reader may repeat the failure without asking the source again.
        CHECK(errors == 1);
        CHECK(source.failures >= 1 && epoch == 3);
        CHECK(digest == reference);
    }

    // Cycle 3: seeks out of order, each with a new epoch and renderer reset,
    // in 300-sample reads, then to the readable end.
    {
        std::uint64_t epoch = 10;
        for (const auto index : {3u, 1u, 4u, 0u, 2u, 5u}) replay(a, outputs, captures[index], 300, epoch++);
        seek(a, frames, epoch);
        ooa_frame* raw{};
        CHECK(api.adm_reader_read(a.reader.get(), 300, &raw, nullptr) == OOA_END && !raw);
        checkpoint(measure, "seeks", 3, frames);
    }

    // Cycle 4: switch to the bed programme and back. The bed alone is exact
    // on every channel; back on the first programme, the capture repeats.
    {
        replay(a, outputs, captures[3], 512, 20);
        const auto at = position(a);
        auto bed = open(source, Programme::bed, 21);
        seek(bed, at, 22);
        prepare(outputs, 22);
        Block block;
        std::uint64_t read = 0;
        while (read < 4 * window)
            CHECK(step(bed, outputs, 384, 22, block, [&](const Block& b) {
                CHECK(b.present[0] && b.present[1] && !b.present[2]);
                read += b.count;
            }));
        bed.reader.reset();
        replay(a, outputs, captures[4], 512, 23);
        checkpoint(measure, "programme_switch", 4, position(a));
    }

    // Cycle 5: readers and renderers go; the held frames keep their signals
    // and render as before with new renderers.
    Opened mapping;
    mapping.track_of_signal = a.track_of_signal;
    mapping.programme = Programme::point_over_bed;
    a.reader.reset();
    for (auto& output : outputs) output.renderer.reset();
    checkpoint(measure, "sessions_destroyed_frames_held", 5, frames);
    {
        Outputs fresh;
        for (auto& h : held) {
            // The held frames are far apart: each starts a renderer generation.
            prepare(fresh, 1);
            auto info = view<ooa_frame_info>();
            CHECK(api.frame_info(h.frame.get(), &info) == OOA_OK);
            Block block;
            block.start = static_cast<std::uint64_t>(info.start_sample);
            block.count = info.sample_count;
            block.epoch = 1;
            block.programme = Programme::point_over_bed;
            CHECK(block.start == h.rendered.start && block.count == h.rendered.length);
            read_signals(h.frame.get(), mapping, block);
            render(h.frame.get(), fresh, block, true);
            block.outputs = &fresh;
            CHECK(h.rendered.compare(block) == block.count);
        }
        release(fresh);
    }
    for (auto& h : held) lifetime::release_held(api, h.frame);
    checkpoint(measure, "held_frames_released", 5, frames);

    // Cycle 6: a fresh reader and renderers in 4096-sample reads.
    {
        auto fresh = open(source, Programme::point_over_bed, 30);
        Outputs renderers;
        prepare(renderers, 30);
        StreamDigest digest;
        Block block;
        Progress progress{measure, 6, frames};
        lifetime::LiveAllocations live;
        while (step(fresh, renderers, max_read, 30, block, [&](const Block& b) { digest.add(b); })) {
            progress(position(fresh));
            if (block.start >= frames / 2) live.observe();
        }
        live.check("streaming", layouts.front().channels * max_read);
        CHECK(digest == reference);
        release(renderers);
    }
    checkpoint(measure, "fresh_sessions_destroyed", 6, frames);
    cancel_reader(source, captures[2]);
    checkpoint(measure, "cancelled", 6, frames);
    if (measure) {
        std::cout << "samples_per_cycle=" << frames;
        for (std::size_t i = 0; i < layouts.size(); ++i)
            std::cout << " pcm" << layouts[i].channels << "_ch0_digest=" << std::hex << reference.outputs[i][0].value
                      << std::dec;
        std::cout << std::endl;
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
