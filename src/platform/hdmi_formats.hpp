// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../transport/inspect_bursts.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace ooa::hdmi {

constexpr std::uint32_t fourcc(const char (&text)[5]) {
    std::uint32_t code = 0;
    for (unsigned i = 0; i < 4; ++i)
        code = (code << 8) | static_cast<unsigned char>(text[i]);
    return code;
}

// Available virtual and physical formats use kAudioStreamAnyRate (0) for
// a range. Fixed and current formats repeat a single rate in all three fields.
struct StreamFormat {
    std::uint32_t id, flags;
    double rate, min_rate, max_rate;
    std::uint32_t channels, bits_per_channel, bytes_per_frame, frames_per_packet, bytes_per_packet;
};

inline bool matches_packet(const StreamFormat& f, double rate, std::uint32_t frames) {
    const bool has_rate = f.rate == 0
        ? f.min_rate > 0 && f.min_rate <= rate && rate <= f.max_rate && std::isfinite(f.max_rate)
        : f.rate == rate && f.min_rate == rate && f.max_rate == rate;
    return has_rate && f.flags == 0x4c && f.channels == 2 && f.bits_per_channel == 16 &&
           f.bytes_per_frame == 4 && f.frames_per_packet == frames && f.bytes_per_packet == frames * 4;
}

struct Match {
    std::string_view kind;
    std::string_view experimental_candidate{};
    std::optional<iec::Format> carrier{};
    std::uint32_t observed_rate{};
};

inline Match classify(const StreamFormat& f) {
    // Exact descriptor tuples observed in https://github.com/mpv-player/mpv/issues/18783.
    const auto observed = [&](std::string_view kind, iec::Format carrier, std::uint32_t rate,
                              std::uint32_t frames, std::string_view name) {
        return matches_packet(f, rate, frames) ? Match{kind, name, carrier, rate} : Match{kind, {}, carrier};
    };
    switch (f.id) {
    case fourcc("lpcm"): return {"linear_pcm"};
    case fourcc("ac-3"): return {"ac3"};
    case fourcc("ec-3"): return {"eac3"};
    case fourcc("cac3"):
        return observed("ac3_iec60958", iec::Format::ac3, 48000, 1536, "ac3_48k");
    case fourcc("cec3"):
    case fourcc("cc+3"):
    case fourcc("cd+3"):
        return observed("undocumented", iec::Format::eac3, 192000, 6144, "eac3_192k");
    case fourcc("mtct"):
    case fourcc("mtc+"):
        return observed("undocumented", iec::Format::truehd_mat, 768000, 15360, "mat_768k");
    default: return {"other"};
    }
}

// The observed MAT descriptor counts four successive two-word frames per
// eight-word OOA carrier frame. This changes neither the bytes nor the clock.
struct PacketView {
    std::uint32_t rate_hz, frames;
};

inline std::optional<PacketView> packet_view(const iec::Inspection& stream) {
    switch (stream.format) {
    case iec::Format::ac3:
    case iec::Format::eac3: return PacketView{stream.rate_hz, stream.min_frames};
    case iec::Format::truehd_mat: return PacketView{stream.rate_hz * 4, stream.min_frames * 4u};
    default: return {}; // No verified DTS carrier ID.
    }
}

// read_output returns whole carrier frames. A two-word MAT callback may
// finish inside one of those frames. Keep the excess for the next callback.
inline std::uint64_t queue_read_bytes(const iec::Inspection& stream, std::uint64_t requested_bytes) {
    const auto stride = 2u * stream.channels;
    return (requested_bytes + stride - 1) / stride * stride;
}

enum class Evidence { documented, experimental, pcm_only, no_match, unknown };

inline Evidence match(const iec::Inspection& stream, const StreamFormat& f) {
    const auto packet = packet_view(stream);
    if (!packet) return Evidence::unknown;
    const auto description = classify(f);
    if (description.carrier != stream.format) return Evidence::no_match;
    if (stream.format == iec::Format::ac3)
        return matches_packet(f, packet->rate_hz, packet->frames) ? Evidence::documented : Evidence::no_match;
    // For undocumented formats require the entire observed tuple. A 44.1 kHz
    // MAT source has the same period size, but a different transmission rate.
    if (packet->rate_hz == description.observed_rate) return Evidence::experimental;
    return Evidence::no_match;
}

// Both sides must describe the same format ID on the very same stream.
// A physical packet shape by itself says nothing about the IOProc buffers.
inline Evidence route(const iec::Inspection& stream, std::span<const StreamFormat> physical,
                      std::span<const StreamFormat> io) {
    if (physical.empty() || io.empty()) return Evidence::unknown;
    const auto pcm = [](const auto& f) { return f.id == fourcc("lpcm"); };
    if (std::ranges::all_of(physical, pcm) && std::ranges::all_of(io, pcm)) return Evidence::pcm_only;
    if (!packet_view(stream)) return Evidence::unknown;
    for (const auto& p : physical) {
        const auto result = match(stream, p);
        if (result == Evidence::no_match) continue;
        for (const auto& v : io)
            if (v.id == p.id && match(stream, v) == result) return result;
    }
    return Evidence::no_match;
}

#ifdef __APPLE__
int report_devices(const iec::Inspection* input);
#endif

} // namespace ooa::hdmi
