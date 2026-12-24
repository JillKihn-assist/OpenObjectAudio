// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/ace_stream.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
using namespace ooa::dts::ace;
using Writer = dts_fixture::Bits;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void lts_filter() {
    // Uncoded spectra, with an absolute lag at the top of the 1,020-symbol
    // alphabet and filter index 1 in the short part of its uniform code.
    Writer first;
    first.put(3, 0b011);
    first.put(10, 1023);
    first.put(4, 1);
    Bits bits(first.data);
    Stream start;
    decode_stream(bits, start, nullptr);
    CHECK(bits.used() == first.count && start.coding_mode == 1 && start.lag == 1022);
    const std::array expected{.064995f, .040695f, .020557f};
    CHECK(start.coefficients == expected && start.spectra[0] == Plane{});
    CHECK(start.lts_filter == 1 && start.lts_bit == -1);

    // A lag delta of +1 wraps to the minimum. The coefficients persist.
    Writer next;
    next.put(3, 0b011);
    next.put(6, 0b001011);
    bits = Bits(next.data);
    Stream repeat{.predictive = true};
    decode_stream(bits, repeat, &start);
    CHECK(bits.used() == next.count && repeat.lag == 3 && repeat.coefficients == expected);
    CHECK(repeat.lts_filter == 1 && repeat.lts_bit == 1);

    Writer last;
    last.put(3, 0b011);
    last.put(6, 0b000110); // -1, new filter
    last.put(5, 31);
    bits = Bits(last.data);
    Stream changed{.predictive = true};
    decode_stream(bits, changed, &repeat);
    CHECK(bits.used() == last.count && changed.lag == 1022);
    CHECK((changed.coefficients == std::array{.615f, .045f, .0225f}));
    CHECK(changed.lts_filter == 28 && changed.lts_bit == 0);
}

// With no coded shapes, all refinement bits can be controlled independently
// of vector quantization. One bit per band goes first, then seven per band.
void refinements(Writer& w, unsigned value) {
    w.put(17, (value & 128) ? 0x1ffff : 0);
    for (unsigned i = 0; i < 17; ++i) w.put(7, value & 127);
}

void prediction() {
    Writer sync;
    sync.put(5, 0b10011); // Full, no LTS, long, spectral hole fill, no boost.
    sync.put(3, 0b011); // +1
    sync.put(3, 0b001); // -1
    sync.put(15, 0x7fff); // Fifteen zero residuals.
    sync.put(3, 2); // No block changes, conditioning 2.
    sync.put(5, 31); // 17 uncoded bands.
    refinements(sync, 165);

    Stream original{.effective_bands = 17};
    Bits bits(sync.data);
    decode_stream(bits, original, nullptr);
    CHECK(bits.used() == sync.count && original.coded_bands == 0 && original.conditioning == 2);
    CHECK(original.refinement[0] == 1 && original.with_offset[0][0] == 587. / 512);
    CHECK(original.with_offset[0][1] == (-1024. + 947. + 150.) / 1024);
    CHECK(original.with_offset[0][2] == (947. - 973. + 150.) / 1024);
    CHECK(original.lognorm[0][0] == 8.85546875 + 587. / 512);
    CHECK(original.lognorm[0][17] == -32 && original.spectra[0][336] == 0);
    // Regardless of the signs used by spectral fill, the reconstructed
    // eight-bin norm must equal the final, refined linear amplitude.
    double energy = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const double x = original.spectra[0][i];
        energy += x * x;
    }
    CHECK(std::abs(std::sqrt(energy) / std::exp2(original.lognorm[0][0]) - 1) < 1e-6);

    Writer pred;
    pred.put(5, 0b10001); // Long, no spectral fill.
    pred.put(18, 0x1ffff); // First residual 01, sixteen more zeros.
    pred.put(4, 1); // Unchanged blocks, conditioning 0, zero uncoded-count delta.
    refinements(pred, 127);
    Stream next{.effective_bands = 17, .predictive = true};
    bits = Bits(pred.data);
    decode_stream(bits, next, &original);
    CHECK(bits.used() == pred.count && next.spectra[0] == Plane{});
    CHECK(next.with_offset[0][0] == (703. - 2.) / 1024);
    CHECK(next.with_offset[0][2] == (70. - 2.) / 1024);
}

Writer mono_curve(unsigned slope) {
    Writer w;
    w.put(5, 0b10001);
    w.put(3, 1);
    w.put(2, 1);
    w.put(15, 0x7fff);
    w.put(3, 0);
    w.put(5, 30); // Sixteen uncoded bands.
    w.put(2, 1);  // Basic model.
    w.put(slope + 1, 1);
    w.put(4, 0);  // No adjustments.
    return w;
}

void coded_shape() {
    // One active eight-bin band, 16 payload bits. The basic curve
    // gives one coarse bit. Rank zero puts every pulse in bin
    // zero and leaves room for a second refinement bit.
    for (unsigned coarse : {0u, 1u}) {
        auto w = mono_curve(0);
        w.put(1, coarse);
        w.put(15, 0);
        Bits bits(w.data);
        Stream stream{.effective_bands = 17};
        decode_stream(bits, stream, nullptr);
        CHECK(bits.left() == 0 && stream.alloc[0] == 15 && stream.refinement[0] == 1);
        const auto expected = 8.85546875 + (coarse ? .125 : -.375);
        CHECK(stream.lognorm[0][0] == expected);
        CHECK(std::abs(stream.spectra[0][0] / std::exp2(expected) - 1) < 1e-6);
        CHECK(std::ranges::all_of(std::span(stream.spectra[0]).subspan(1), [](float x) { return !x; }));
    }
}

void per_bin_boost() {
    // Eight bins: the initial estimate is quota - 9. Add 6 below 16,
    // 3 in [16,24), and zero above. At quota 25 the multiplier halves.
    constexpr struct { unsigned quota; int width; } cases[]{{6,0}, {7,1}, {24,3}, {25,2}, {26,3}, {34,3}};
    for (const auto c : cases) {
        // Adjust the slope code length for byte alignment. With just
        // band zero coded, the slope has no effect on the curve.
        auto w = mono_curve((8 - c.quota % 8) % 8);
        w.data.resize((w.count + c.quota) / 8);
        Bits bits(w.data);
        Stream stream{.effective_bands = 17, .options = {.refinement = Refinement::per_bin}};
        decode_stream(bits, stream, nullptr);
        CHECK(stream.refinement[0] == c.width && stream.alloc[0] == static_cast<int>(c.quota) - c.width);
        CHECK(stream.unallocated == 0);
    }
}

void single_side() {
    // Table 9-70 measures bits per bin across the stereo stream. At
    // 12 bits over 16 bins, the first refinement rounds to zero. A
    // three-pulse collision uses six rank bits and one sign bit.
    for (unsigned side : {0u, 1u}) {
        Writer w;
        w.put(3, 1 - side);
        w.put(4, 1); // No LTS, long, no SHF, no boost.
        w.put(7, 0b0100001); // +9, then zero residuals.
        w.put(2, 1);
        w.put(15, 0x7fff);
        w.put(3, 0);
        w.put(5, 30); // One coded band.
        w.put(4, 0);  // No MS-mono bands.
        w.put(9, 0b010010000); // Basic curve, slope index 2.
        auto extended = w;
        w.put(12, 0b000000100000);
        Stream s{.channels = 2, .effective_bands = 17};
        Bits bits(w.data);
        decode_stream(bits, s, nullptr);
        CHECK(bits.used() == 64 && s.first == side && s.active == 1);
        CHECK(s.refinement[0] == 0 && s.alloc[0] == 12 && s.unallocated == 0);
        CHECK(s.lognorm[side][0] == 8.85546875 + 9 - .25);
        CHECK(s.spectra[1 - side] == Plane{});
        CHECK(std::abs(s.spectra[side][0] / std::exp2(s.lognorm[side][0]) + 1) < 1e-6);

        // Reserve one suffix bit per active channel. Alternating tail
        // indices precede the shape. Its five unused bits refine bands
        // zero through four, halving the correction on the suffix.
        extended.put(16, 0xaaaa);
        extended.put(12, 0b000000100000);
        bits = Bits(extended.data);
        Stream tail{.channels = 2, .effective_bands = 17, .options = {.refinement = Refinement::per_bin_tail}};
        decode_stream(bits, tail, nullptr);
        CHECK(bits.used() == 80 && tail.spectra == s.spectra && tail.unallocated == 0);
        for (unsigned b = 1; b < 17; ++b) {
            CHECK(tail.refinement[b] == 1);
            const double primary = 9 * 947. / 1024;
            const double late = b <= 4 ? -.125 : 0;
            CHECK(tail.with_offset[side][b] == primary + (b % 2 ? .25 : -.25) + late);
        }
    }
}

void high_resolution() {
    // The threshold uses the complete stream byte count. With only L
    // coded in a stereo stream the threshold is still 1,360 bits.
    for (const unsigned bytes : {169u, 170u}) {
        Writer w;
        w.put(4, 0b0010);
        if (bytes == 170) w.put(1, 1);
        w.put(3, 0b011); // Long, spectral hole fill, no boost.
        w.put(3, 1);
        w.put(2, 1);
        w.put(15, 0x7fff);
        w.put(3, 0);
        w.put(5, 31);
        refinements(w, 128);
        w.data.resize(bytes);
        Stream s{.channels = 2, .effective_bands = 17};
        Bits bits(w.data);
        decode_stream(bits, s, nullptr);
        CHECK(s.highres == (bytes == 170) && !s.short_frame && s.shf);
        CHECK(s.active == 1 && s.first == 0 && s.with_offset[0][0] == 1. / 512);
        CHECK(bits.used() == w.count && s.spectra[1] == Plane{});
        CHECK(std::ranges::any_of(s.spectra[0], [](float x) { return x != 0; }));
    }
}

void block_changes() {
    // 44.1 kHz has six narrow bands. In a short frame a direct +1
    // change on band six takes the block count to sixteen.
    Writer short_block;
    short_block.put(3, 0); // Stereo, right only.
    short_block.put(5, 0b01011); // No LTS, short, THF, no boost.
    short_block.put(4, 1);
    short_block.put(16, 0xffff);
    short_block.put(4, 0b1000); // Changes, direct uniform.
    short_block.put(4, 6); // Seven bands.
    short_block.put(12, 3 << 10); // -3, then five unchanged.
    short_block.put(2, 1); // +1
    short_block.put(7, 31);
    refinements(short_block, 0);
    Bits bits(short_block.data);
    Stream right{.rate = 44100, .channels = 2, .effective_bands = 17};
    decode_stream(bits, right, nullptr);
    CHECK(bits.used() == short_block.count && right.short_frame && right.thf);
    CHECK(right.first == 1 && right.active == 1 && right.lognorm[0][0] == -32);
    CHECK(right.with_offset[1][0] == -255. / 512);
    CHECK(right.blocks[0] == 1 && right.blocks[1] == 8 && right.blocks[6] == 16 && right.blocks[7] == 8);

    Writer differential;
    differential.put(5, 0b10001);
    differential.put(3, 1);
    differential.put(2, 1);
    differential.put(15, 0x7fff);
    differential.put(2, 3); // Differential unary.
    differential.put(4, 2);
    differential.put(8, 0b00101001); // -1, +1, -1
    differential.put(7, 31);
    refinements(differential, 255);
    bits = Bits(differential.data);
    Stream block{.effective_bands = 17};
    decode_stream(bits, block, nullptr);
    CHECK(bits.used() == differential.count);
    CHECK(block.blocks[0] == 8 && block.blocks[1] == 1 && block.blocks[2] == 8 && block.blocks[16] == 8);
}
} // namespace

int main() try {
    lts_filter();
    prediction();
    coded_shape();
    per_bin_boost();
    single_side();
    high_resolution();
    block_changes();
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
}
