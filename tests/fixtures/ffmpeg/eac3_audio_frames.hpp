// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mono_frame.hpp"

namespace eac3_fixture {

// Standard stereo coupling first starts after an uncoupled audio block.
// Subbands 7..9 use the default grouping or its explicit two-bit equivalent.
inline Frame late_coupling_frame(bool explicit_first) {
    Frame frame;
    frame.bytes.resize(3520);
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(frame.bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(16, 1759);        // independent ID 0, 1760 words
    put(8, 0x34);         // 48 kHz, six blocks, stereo
    put(5, 16);
    put(5, 31);
    put(4, 0);
    put(2, 2);            // per-block exponents, no AHT
    put(10, explicit_first ? 8 : 0); // Optional explicit fast gains.
    put(7, 0b0110000);    // coupling starts in block 1
    put(4, 15);           // L and R use D45
    put(6, 48);           // D45 for coupling channel only
    put(24, 0);           // reuse exponents
    put(10, 0);           // converter exponents
    put(10, 1023);        // 16-bit mantissas
    put(1, 0);
    for (int block = 0; block < 6; ++block) {
        put(2, 0);        // no dynrng or SPX
        if (block == 1) {
            put(2, 0);
            put(8, 0x77); // bins 121..156
            put(1, explicit_first);
            if (explicit_first) put(2, 2);
            for (int ch = 0; ch < 2; ++ch) {
                put(2, 0);
                put(16, 0x3030);
            }
        }
        if (block >= 2) put(2, 0); // reuse coordinates
        put(block ? 1 : 4, 0);
        if (!block) {
            put(6, 16);
            put(6, 16);
            for (int ch = 0; ch < 2; ++ch) {
                put(4, 0);
                for (int group = 0; group < 10; ++group) put(7, 62);
                put(2, 0);
            }
        }
        if (block == 1) {
            put(4, 0);
            for (int group = 0; group < 3; ++group) put(7, 62);
        }
        if (explicit_first) {
            put(1, 1);
            if (block) put(3, 4); // The coupling channel joins at block 1.
            put(6, 0b100100);     // Both full-band channels use the same default.
        }
        put(1, 0);
        if (block) put(block == 1 ? 6 : 1, 0);
        pos += 121 * 16;
        if (block) {
            put(16, 8192);
            pos += 35 * 16;
        }
        pos += 121 * 16;
    }
    frame.audio_end = pos;
    update_crc(frame.bytes);
    return frame;
}

enum class PhaseCase { fixed_bands, with_skips, regroup };

// Stereo, with phase inversion enabled only on the first (silent) block.
// Both channels have the same coordinates throughout, so subsequent
// coupling mantissas must feed identical, in-phase signals to L and R.
inline Frame phase_change(bool repeat_coordinates, PhaseCase mode = PhaseCase::fixed_bands) {
    const bool skips = mode == PhaseCase::with_skips;
    const bool regroup = mode == PhaseCase::regroup;
    const int first_tone = regroup ? 2 : 1;
    Frame frame;
    frame.bytes.resize(1536);
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(frame.bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(16, 0);           // independent ID 0, fill in the frame length below
    put(8, 0x34);         // 48 kHz, six blocks, stereo
    put(5, 16);
    put(5, 31);
    put(4, 0);
    put(2, 2);            // per-block exponents, no AHT
    put(10, skips ? 2 : 0); // optional skip fields
    if (regroup) put(8, 0b11111000); // Three bands, then two, then three again.
    else put(7, 0b1110000);
    put(6, 63);           // D45 for the coupling channel, left and right
    put(30, 0);           // reuse exponents
    put(10, 0);           // converter exponents
    put(10, 1023);        // 16-bit mantissas
    put(1, 0);
    for (int block = 0; block < 6; ++block) {
        put(2, 0);        // no dynrng or SPX
        if (block <= first_tone) {
            put(1, 0);    // standard coupling
            put(1, !block);
            put(8, 0);    // bins 37..72
            put(1, regroup && block);
            if (regroup && block) put(2, block == 1); // Merge the top pair for block one only.
        }
        for (int ch = 0; ch < 2; ++ch) {
            const bool repeat = repeat_coordinates && block == first_tone;
            if (block) put(1, repeat);
            if (!block || repeat) {
                put(2, 0);
                put(24, 0x303030);
            }
        }
        if (!block) put(3, regroup ? 1 : 7); // Invert the hidden band or all three.
        put(block ? 1 : 2, 0); // rematrixing
        if (!block) {
            for (int ch = 0; ch < 3; ++ch) {
                put(4, 0);
                for (int group = 0; group < 3; ++group) put(7, 62);
                if (ch) put(2, 0);
            }
        }
        put(1, 0);         // no converter SNR
        put(block ? 1 : 6, 0); // coupling leak
        if (skips) {
            put(1, 1);
            put(9, 2);
            frame.skips.push_back({pos, 16, 0x3570u + static_cast<unsigned>(block)});
            put(16, frame.skips.back().value);
        }
        const int bin = regroup ? 61 : 37;
        pos += bin * 16;
        put(16, block >= first_tone ? 8192 : 0);
        pos += (72 - bin + 37) * 16; // remaining coupled bins, R
    }
    frame.audio_end = pos;
    // Minimal word count leaves fewer than 16 spare bits. Re-transmitting
    // a 26-bit coordinate requires either new space or removal of skip data.
    const unsigned words = (pos + 18 + 15) / 16;
    frame.bytes.resize(2 * words);
    write(frame.bytes, 21, 11, words - 1);
    update_crc(frame.bytes);
    return frame;
}

// Mono, exponent 6 and SNR offset 0. Fast gain code 7 in block zero
// selects BAP 10/9 for bins 0..27/28..72. The default code 4 selects
// BAP 7/6 for the same ranges in all following blocks.
inline Frame fast_gain_reset(bool explicit_gain) {
    Frame frame;
    frame.bytes.resize(384);
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(frame.bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(16, 191);
    put(8, 0x32);
    put(5, 16);
    put(5, 31);
    put(4, 0);
    put(2, 2);
    put(10, 8);          // fast gain syntax enabled
    put(2, 3);           // D45
    put(10, 0);          // reuse exponents in remaining blocks
    put(5, 0);
    put(10, 240);
    put(1, 0);
    for (int block = 0; block < 6; ++block) {
        put(2, 0);
        if (!block) {
            put(6, 0);
            put(4, 6);
            for (int group = 0; group < 6; ++group) put(7, 62);
            put(2, 0);
            put(4, 0b1111);
        } else if (explicit_gain) {
            put(4, 0b1100);
        } else {
            put(1, 0);
        }
        put(1, 0);
        put(block ? 6 : 9, block ? 8 : 0);
        pos += block ? 27 * 6 + 45 * 5 : 27 * 9 + 45 * 8;
    }
    frame.audio_end = pos;
    update_crc(frame.bytes);
    return frame;
}

} // namespace eac3_fixture
