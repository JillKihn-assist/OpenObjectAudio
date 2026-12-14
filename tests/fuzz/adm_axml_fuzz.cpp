// SPDX-License-Identifier: Apache-2.0
// ADM metadata (ITU-R BS.2076) and its CHNA track list as AdmReader binds
// them, without spending fuzzing effort on the container: the input is a
// little-endian 32-bit CHNA length, the CHNA payload, then the AXML text. The
// harness wraps them in a small valid RIFF file whose PCM has one 16-bit
// channel per CHNA track (at most 32).
#include "adm_fuzz.hpp"

#include <algorithm>

namespace {

void put(std::string& out, std::uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i)
        out.push_back(static_cast<char>(value >> (8 * i)));
}

std::string chunk(std::string_view id, std::string_view body) {
    std::string out(id);
    put(out, body.size(), 4);
    out.append(body);
    if (body.size() % 2)
        out.push_back('\0');
    return out;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view input(reinterpret_cast<const char*>(data), size);
    if (input.size() < 4)
        return 0;
    const std::size_t chna_size = std::min<std::size_t>(
        input.size() - 4, std::uint32_t(data[0]) | std::uint32_t(data[1]) << 8 | std::uint32_t(data[2]) << 16 |
                              std::uint32_t(data[3]) << 24);
    const auto chna = input.substr(4, chna_size);
    const auto axml = input.substr(4 + chna_size);

    // numTracks leads the CHNA payload.
    const unsigned tracks = chna.size() >= 2 ? std::uint8_t(chna[0]) | std::uint8_t(chna[1]) << 8 : 1;
    const unsigned channels = std::clamp(tracks, 1u, 32u);
    std::string fmt;
    put(fmt, 1, 2); // PCM
    put(fmt, channels, 2);
    put(fmt, 48000, 4);
    put(fmt, 48000 * channels * 2, 4);
    put(fmt, channels * 2, 2);
    put(fmt, 16, 2);
    std::string pcm;
    for (unsigned frame = 0; frame < 6; ++frame)
        for (unsigned channel = 0; channel < channels; ++channel)
            put(pcm, std::uint16_t(1000 * (frame + 1) - 300 * channel), 2);

    std::string body = "WAVE";
    body += chunk("fmt ", fmt) + chunk("data", pcm) + chunk("chna", chna) + chunk("axml", axml);
    ooa::fuzz::exercise_adm(chunk("RIFF", body), static_cast<std::uint32_t>(chna_size));
    return 0;
}
