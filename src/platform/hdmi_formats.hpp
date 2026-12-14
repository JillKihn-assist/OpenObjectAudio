// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cmath>
#include <cstdint>
#include <string_view>

namespace ooa::hdmi {

constexpr std::uint32_t fourcc(const char (&text)[5]) {
    std::uint32_t code = 0;
    for (unsigned i = 0; i < 4; ++i)
        code = (code << 8) | static_cast<unsigned char>(text[i]);
    return code;
}

// One available physical format on one output stream. Core Audio uses
// kAudioStreamAnyRate (0) for a range and repeats a fixed rate in all three fields.
struct PhysicalFormat {
    std::uint32_t id, flags;
    double rate, min_rate, max_rate;
    std::uint32_t channels, bits_per_channel, bytes_per_frame, frames_per_packet, bytes_per_packet;
};

struct Match {
    std::string_view kind;
    std::string_view experimental_candidate{};
};

inline Match classify(const PhysicalFormat& format) {
    // Match the descriptor tuples observed in https://github.com/mpv-player/mpv/issues/18783.
    // The undocumented IDs and flags describe observations on one route.
    const auto matches = [&](double rate, std::uint32_t frames) {
        const bool has_rate = format.rate == 0
            ? format.min_rate > 0 && format.min_rate <= rate && rate <= format.max_rate &&
                  std::isfinite(format.max_rate)
            : format.rate == rate && format.min_rate == rate && format.max_rate == rate;
        return has_rate && format.flags == 0x4c && format.channels == 2 &&
               format.bits_per_channel == 16 && format.bytes_per_frame == 4 &&
               format.frames_per_packet == frames && format.bytes_per_packet == frames * 4;
    };
    switch (format.id) {
    case fourcc("lpcm"): return {"linear_pcm"};
    case fourcc("ac-3"): return {"ac3"};
    case fourcc("ec-3"): return {"eac3"};
    case fourcc("cac3"):
        return {"ac3_iec60958", matches(48000, 1536) ? "ac3_48k" : ""};
    case fourcc("cec3"):
    case fourcc("cc+3"):
    case fourcc("cd+3"):
        return {"undocumented", matches(192000, 6144) ? "eac3_192k" : ""};
    case fourcc("mtct"):
    case fourcc("mtc+"):
        return {"undocumented", matches(768000, 15360) ? "mat_768k" : ""};
    default: return {"other"};
    }
}

} // namespace ooa::hdmi
