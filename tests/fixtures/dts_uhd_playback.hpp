// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_hoa.hpp"

namespace dts_uhd_fixture::playback {

enum class Mix { smooth, instant, dependent };

// TS 103 491 Tables 7-7 to 7-9. Single-packet R128 measurement.
// Low DRC has an explicit curve, medium disables compression, high
// uses the decoder default. The instant variant omits only smoothing.
inline void levels(Bits& md, unsigned loudness, bool smoothing) {
    Bits block;
    block.put(2, 0b10); block.put(6, loudness); block.put(2, 3);
    block.put(1, 1); block.put(4, 15); block.put(15, 11482);
    block.put(1, smoothing);
    if (smoothing)
        for (unsigned code : {5u, 44u, 20u, 63u, 33u, 53u}) block.put(6, code);
    block.put(1, 1); block.put(4, 0); block.put(1, 0);
    block.put(2, 0);
    md.put(5, 1); // No scale table, static metadata present.
    uhd_fixture::variable(md, 0, {0, 6, 9, 12});
    uhd_fixture::variable(md, static_cast<unsigned>(block.data.size()) - 3, {5, 7, 9, 11});
    for (auto byte : block.data) md.put(8, byte);
}

inline Bytes metadata(unsigned au, unsigned ap, bool smoothing) {
    Bits md;
    md.put(8, 1);
    uhd_fixture::variable(md, ap, {0, 2, 4, 4});
    md.put(4, 0);
    group_data::id(md, ap ? 11 : 7);
    if (au % 4 == 0) {
        // §5.2.2.2. AP0 changes from -24 to -32 dB. AP1 stays at -18 dB.
        levels(md, ap ? 45 : au ? 8 : 28, smoothing);
        md.put(1, 0); // No studio.
        md.put(3, 0b101); md.put(3, 6); md.put(3, 7); md.put(1, 0);
        uhd_fixture::variable(md, 3, {1, 4, 4, 8});
        md.put(4, 0); md.put(1, 0); // Waveform zero, no per-object loudness.
        md.put(1, ap == 0);
        if (!ap) {
            md.put(1, 1); md.put(2, 3); md.put(3, 7); // +12 dB to mute.
            md.put(3, 3); md.put(3, 2); // ±45° azimuth, ±30° elevation.
        }
        md.put(4, 0); // One waveform, basic renderer.
        md.put(3, 1); md.put(8, ap ? 100 : 120); // Unity at FL or C.
        md.put(2, 0); // Zero elevation, hold at tick 512.
        md.put(2, 3); md.put(5, 0); // Instantaneous panning.
    } else md.put(5, 0b11000); // Active, retain position and smoothing.
    md.put(1, 0);
    return md.data;
}

// 8 × 1024 samples at 48 kHz. All variants use the same XLL ramp
// (-1)^t (1000 + t) / 32768. AP1 also sends it to FL and includes AP0.
inline Bytes stream(Mix mix) {
    std::vector<uhd_fixture::Presentation> presentations(1);
    if (mix == Mix::dependent) presentations.emplace_back().dependencies = 1;
    Bytes bytes;
    for (unsigned au = 0; au < 8; ++au) {
        const bool sync = au % 4 == 0;
        std::vector<Bytes> chunks;
        for (unsigned ap = 0; ap < presentations.size(); ++ap)
            chunks.push_back(metadata(au, ap, mix != Mix::instant));
        auto [common, set] = hoa_xll(1, au * 1024);
        const auto unit = uhd_fixture::frame(sync, std::move(chunks),
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
            true, 1024, 2, 0, presentations, true, true);
        bytes.insert(bytes.end(), unit.begin(), unit.end());
    }
    return bytes;
}

// The first logical waveform of stream(Mix::smooth) arrives across
// two physical AUs. Metadata is available throughout the initial wait.
inline Bytes delayed() {
    auto [common, set] = hoa_xll(1, 0);
    const std::vector<uhd_fixture::Audio> chunks{{2, 0x40, common}, {3, 0x41, set}};
    constexpr unsigned split = 8;
    uhd_fixture::Pbr lead{Bytes(common.begin(), common.begin() + split), 0, 1};
    uhd_fixture::Pbr tail{Bytes(common.begin() + split, common.end())};
    tail.payload.insert(tail.payload.end(), set.begin(), set.end());
    Bytes bytes = uhd_fixture::frame(true, {metadata(0, 0, true)}, chunks, true, 1024, 2, 0,
                                     {uhd_fixture::Presentation{}}, false, true, std::move(lead));
    const auto next = uhd_fixture::frame(false, {metadata(1, 0, true)}, chunks, true, 1024, 2, 0,
                                         {uhd_fixture::Presentation{}}, false, true, std::move(tail));
    bytes.insert(bytes.end(), next.begin(), next.end());
    return bytes;
}

} // namespace dts_uhd_fixture::playback
