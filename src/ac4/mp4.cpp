// SPDX-License-Identifier: Apache-2.0
#include "mp4.hpp"
#include "frame_clock.hpp"

#include <ooa/bit_reader.hpp>

#include <algorithm>
#include <array>
#include <utility>

namespace ooa::ac4 {
namespace {
using namespace mp4;

// The DSI describes the track and presentation clocks. Per-frame
// substream directories come from the TOC.
class Dsi {
    BitReader bits;
    std::uint64_t base;

    std::uint64_t offset() const { return base + bits.position() / 8; }
    unsigned get(unsigned width) {
        std::uint64_t value{};
        if (!bits.read(width, value)) invalid(offset(), "truncated AC-4 DSI field");
        return static_cast<unsigned>(value);
    }
    void skip(unsigned width) {
        if (!bits.skip(width)) invalid(offset(), "truncated AC-4 DSI payload");
    }

    void content() {
        if (get(1)) {
            skip(3); // content classifier
            if (get(1)) skip(8 * get(6)); // language tag
        }
    }

    // TS 103 190-1, E.4b.
    void substream() {
        const auto mode = get(5);
        skip(2);
        if (get(1)) skip(5); // bitrate indicator
        if (mode >= 7 && mode <= 10) skip(1);
        content();
    }

    // TS 103 190-1, E.4a. DSI v1 moves the presentation version to
    // the envelope and uses configuration 31 for the single-stream case.
    void presentation_v0(bool envelope) {
        bool single = !envelope && get(1);
        const auto config = get(5);
        if (envelope) single = config == 31;
        else skip(5);
        if (config != 6) {
            skip(3);
            if (get(1)) skip(5); // presentation_id
            skip(2 + 5 + 10); // frame rate multiplier and EMDF
            if (envelope) skip(24); // channel groups
            if (single) {
                substream();
            } else {
                skip(1); // b_hsf_ext
                constexpr std::array<unsigned, 6> counts{2, 2, 2, 3, 3, 1};
                if (config < counts.size()) {
                    for (unsigned i = 0; i < counts[config]; ++i) substream();
                } else {
                    skip(8 * get(7));
                }
            }
            skip(1); // b_pre_virtualized
        }
        if (config == 6 || get(1)) skip(15 * get(7)); // additional EMDF substreams
        (void)bits.align_to_byte();
    }

    // TS 103 190-2, E.11.1.
    void group() {
        skip(2);
        const auto channels = get(1);
        const auto count = get(8);
        for (unsigned i = 0; i < count; ++i) {
            skip(2);
            if (get(1)) skip(5); // bitrate indicator
            if (channels) {
                skip(24);
            } else {
                if (get(1)) { // A-JOC
                    if (!get(1)) skip(4);
                    skip(6);
                }
                skip(4); // object composition
            }
        }
        content();
    }

    // TS 103 190-2, E.10.1 and E.12.1.
    void presentation_v1(Mp4Config& dsi) {
        Mp4Config::Clock clock;
        const auto config = get(5);
        if (config != 6) {
            skip(3);
            if (get(1)) clock.id = get(5);
            // Tables E.12–13 encode powers of two. §6.2.1.4 only
            // signals fractions for presentations with factor 1.
            const auto rate = dsi.frame_rate_index;
            const auto max_factor = (rate >= 2 && rate <= 4) ? 4u :
                                    (rate <= 1 || (rate >= 7 && rate <= 9)) ? 2u : 1u;
            const auto clock_offset = offset();
            clock.factor = 1u << get(2);
            clock.fraction = 1u << get(2);
            if (clock.factor > max_factor || (clock.factor > 1 && clock.fraction > 1) ||
                FrameClock::audio_rate_index(rate, clock.fraction) == UINT32_MAX)
                invalid(clock_offset, "invalid AC-4 DSI presentation clock");
            skip(5 + 10); // EMDF
            if (get(1)) {
                const auto mode = get(5);
                if (mode >= 11 && mode <= 14) skip(3);
                skip(24);
            }
            if (get(1) && get(1)) skip(2); // different channel-coded core
            if (get(1)) {
                skip(1);
                skip(8 * get(8)); // presentation filter
            }
            if (config == 31) {
                group();
            } else {
                skip(1); // b_multi_pid
                if (config > 5) {
                    skip(8 * get(7));
                } else {
                    const auto count = config == 5 ? get(3) + 2 : (config < 3 ? 2u : 3u);
                    for (unsigned i = 0; i < count; ++i) group();
                }
            }
            skip(1); // b_pre_virtualized
        }
        if (config == 6 || get(1)) skip(15 * get(7));
        if (get(1)) skip(66); // presentation bitrate
        if (get(1)) {
            (void)bits.align_to_byte();
            skip(8 * get(16)); // presentation name
            skip(11 * get(5)); // alternative targets
        }
        (void)bits.align_to_byte();
        if (bits.remaining_bits()) {
            skip(6);
            if (get(1)) clock.id = get(9); // E.11: overrides the short ID.
            else skip(1);
        }
        // Bitstream v1 wrappers can also carry a legacy outer ID (§4.6).
        if (config != 6 && dsi.bitstream_version == 2 && (clock.id || dsi.presentations == 1))
            dsi.v1_clocks.push_back(clock);
    }

public:
    explicit Dsi(const Box& box) : bits(box.body), base(box.body_offset) {}

    Mp4Config parse() {
        Mp4Config config;
        config.dsi_version = get(3);
        if (config.dsi_version > 1) fail(Issue::unsupported, base, "unsupported AC-4 DSI version");
        config.bitstream_version = get(7);
        if (config.bitstream_version > 2) fail(Issue::unsupported, base, "unsupported AC-4 bitstream version");
        config.sample_rate = get(1) ? 48000 : 44100;
        config.frame_rate_index = get(4);
        config.presentations = get(9);
        if (config.dsi_version == 0) {
            for (unsigned i = 0; i < config.presentations; ++i) presentation_v0(false);
        } else {
            // TS 103 190-2, E.6.1. pres_bytes includes the skip area and
            // allows a directory reader to pass over unknown presentations.
            if (config.bitstream_version > 1 && get(1)) {
                skip(16); // short_program_id
                if (get(1)) skip(128); // program_uuid
            }
            skip(66); // ac4_bitrate_dsi
            (void)bits.align_to_byte();
            for (unsigned i = 0; i < config.presentations; ++i) {
                const auto version = get(8);
                auto length = get(8);
                if (length == 255) length += get(16);
                // A short record must never consume the following one.
                auto entry = *this;
                if (!entry.bits.limit(8 * length)) invalid(offset(), "truncated AC-4 DSI presentation");
                if (version == 0) entry.presentation_v0(true);
                if (version == 1) entry.presentation_v1(config);
                skip(8 * length);
            }
            std::ranges::sort(config.v1_clocks, {}, &Mp4Config::Clock::id);
        }
        if (bits.remaining_bits()) invalid(offset(), "data after AC-4 DSI");
        return config;
    }
};

// TS 103 190-1 and -2, Table E.1. At 29.97 fps the alternative 48 kHz
// media clock carries variable deltas; preserve them from stts or trun.
constexpr std::array<unsigned, 14> ticks{
    2002, 2000, 1920, 8008, 1600, 1001, 1000, 960, 4004, 800, 480, 2002, 400, 2048
};

struct Ac4Format : CodedAudio {
    using File = Mp4File;
    using Track = Mp4Track;
    static constexpr auto composition_error = "composition offsets in an AC-4 track";

    static bool selected(const File& file) { return file.ac4_entry_seen; }
    static bool select(File& file, Mp4Summary& summary, const std::vector<Box>& entries) {
        summary.ac4 = find(entries, code("ac-4")) != nullptr;
        file.ac4_entry_seen |= summary.ac4;
        return summary.ac4;
    }

    static void configure(Track& track, const Mp4Summary& summary, const std::vector<Box>& info,
                          const std::vector<Box>& entries) {
        const auto boxes = audio_boxes(summary, info, entries, "AC-4");
        const auto& entry = entries.front();
        if (std::ranges::count(boxes, code("dac4"), &Box::type) != 1)
            invalid(entry.offset, "expected one dac4 box");
        const auto& dac4 = *find(boxes, code("dac4"));
        auto config = Dsi(dac4).parse();
        const auto rate = config.frame_rate_index;
        if (rate >= ticks.size() || (config.sample_rate == 44100 && rate != 13))
            invalid(dac4.offset, "reserved AC-4 frame rate");
        const auto clock = rate == 8 || rate == 11 || (rate == 3 && track.timescale != 48000)
                               ? 240000 : config.sample_rate;
        if (track.timescale != clock) invalid(entry.offset, "AC-4 timescale disagrees with dac4");
        track.entries.push_back(std::move(config));
    }

    void validate(const Track& track, const Sample& sample) const {
        if (!sample.size) invalid(sample.offset, "empty AC-4 sample");
        if (sample.size > 0xffffff) fail(Issue::unsupported, sample.offset, "AC-4 sample exceeds 24-bit size");
        media_extent(media, sample, "AC-4");
        const auto rate = track.entries.front().frame_rate_index;
        const bool valid_duration = rate == 3 && track.timescale == 48000
                                        ? sample.duration == 1601 || sample.duration == 1602
                                        : sample.duration == ticks[rate];
        if (!valid_duration) invalid(sample.offset, "AC-4 sample duration disagrees with dac4");
    }

    static void finish(File& file) {
        if (selected(file) && !file.movie_timescale) invalid(0, "empty movie timescale");
    }
};
} // namespace

Mp4File read_mp4(std::uint64_t size, const ReadAt& read) {
    return mp4::read_index<Ac4Format>(size, read, {});
}

Mp4Result read_sample(const Mp4Track& track, const Mp4Sample& sample,
                      const ReadAt& read, std::vector<std::uint8_t>& framed,
                      Ac4Inspection& info, bool detailed) {
    info = {};
    const auto n = sample.size;
    const unsigned header = n < 0xffff ? 4 : 7;
    framed.resize(header + n);
    framed[0] = 0xac;
    framed[1] = 0x40;
    if (header == 7) {
        framed[2] = framed[3] = 0xff;
        framed[4] = static_cast<std::uint8_t>(n >> 16);
    }
    framed[header - 2] = static_cast<std::uint8_t>(n >> 8);
    framed[header - 1] = static_cast<std::uint8_t>(n);
    if (!read(sample.offset, std::span(framed).subspan(header)))
        return {Mp4Result::Status::read_error, sample.offset, "cannot read AC-4 sample"};
    if (detailed) info = inspect_ac4_frame(framed, true);
    else static_cast<Ac4Result&>(info) = probe_ac4_frame(framed, true);
    if (info.status != Ac4Status::frame_ready)
        return {Mp4Result::Status::invalid_data, sample.offset, std::string(info.error)};
    const auto& frame = info.frame;
    const auto& config = track.entries.front();
    // TS 103 190-2 E.6.1 permits different presentation counts in DSI v1 and TOC.
    if (frame.bitstream_version != config.bitstream_version || frame.sample_rate != config.sample_rate ||
        frame.frame_rate_index != config.frame_rate_index ||
        (config.dsi_version == 0 && frame.presentations != config.presentations))
        return {Mp4Result::Status::invalid_data, sample.offset, "AC-4 TOC disagrees with dac4"};
    // E.6.1 also allows different orders. Match by ID, or by uniqueness
    // when both directories contain only one anonymous presentation.
    for (const auto& p : info.programs) {
        if (p.version != 1 || p.config == 6 || (!p.id && frame.presentations != 1)) continue;
        for (const auto& clock : std::ranges::equal_range(config.v1_clocks, p.id, {}, &Mp4Config::Clock::id))
            if (clock.factor != p.rate_factor || clock.fraction != p.rate_fraction)
                return {Mp4Result::Status::invalid_data, sample.offset, "AC-4 presentation clock disagrees with dac4"};
    }
    if (sample.sync != frame.iframe_global)
        return {Mp4Result::Status::invalid_data, sample.offset, "AC-4 sync flag disagrees with TOC"};
    return {};
}
} // namespace ooa::ac4
