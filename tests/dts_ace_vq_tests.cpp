// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/ace_stream.hpp"

#include <cmath>
#include <stdexcept>

namespace {
using namespace ooa::dts::ace;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void near(double value, double expected) {
    CHECK(std::abs(value - expected) < 1e-6);
}

double energy(std::span<const float> x) {
    double result = 0;
    for (float v : x) result += v * v;
    return result;
}

void pairs() {
    // The eight-bin two-pulse code consists of the 36 unordered pairs
    // including repetitions. A collision has only one sign bit.
    Stream stream;
    unsigned index = 0;
    for (unsigned i = 0; i < 8; ++i) {
        for (unsigned j = i; j < 8; ++j, ++index) {
            const auto signs = i == j ? 1u : 2u;
            const auto width = index < 28 ? 5u : 6u;
            for (unsigned polarity = 0; polarity < (1u << signs); ++polarity) {
                const auto word = ((width == 5 ? index : index + 28) << signs) | polarity;
                const std::uint8_t byte[]{static_cast<std::uint8_t>(word << (8 - width - signs))};
                Bits bits(byte);
                std::array<float, 8> x;
                read_vector(bits, stream, 0, 6, 8, 1, 1, x);
                CHECK(bits.used() == width + signs);
                const double level = i == j ? 1 : std::sqrt(.5);
                near(x[i], polarity >> (signs - 1) ? -level : level);
                near(x[j], polarity & 1 ? -level : level);
                near(energy(x), 1);
            }
        }
    }
    // The same allocation with only seven bits remaining cannot carry
    // the longest index and two signs. A single pulse fits.
    const std::uint8_t byte[]{0xb0};
    Bits bits(byte);
    std::array<float, 8> x;
    read_vector(bits, stream, 0, 6, 7, 1, .25f, x);
    CHECK(bits.used() == 4 && x[5] == -.25f);
    near(energy(x), .0625);
}

void large_index() {
    // The 44.1 kHz 208-line band has C(212,5) = 3,403,031,632
    // unsigned shapes at K=5. Its final index needs all 32 bits.
    Stream stream;
    stream.rate = 44100;
    const std::uint8_t bytes[]{255, 255, 255, 255, 0x80};
    Bits bits(bytes);
    std::array<float, 208> x;
    read_vector(bits, stream, 20, 36, 37, 1, .5f, x);
    CHECK(bits.used() == 33 && x.back() == -.5f);
    near(energy(x), .25);
}

void splits() {
    // Q=4. The uniform code has three 2-bit words and two 3-bit words.
    const std::uint8_t bytes[]{0b01101101, 0xc0}; // 01, 10, 110, 1|11
    Bits bits(bytes);
    const auto lower = partition(bits, 13, 8, 3, Partition::joint);
    const auto centre = partition(bits, 13, 8, 3, Partition::joint);
    const auto upper = partition(bits, 13, 8, 3, Partition::joint);
    const auto end = partition(bits, 13, 8, 3, Partition::joint);
    CHECK(bits.used() == 10);
    CHECK(!lower.final && lower.bits1 == 1 && lower.bits2 == 10);
    CHECK(!centre.final && centre.bits1 == 6 && centre.bits2 == 5);
    CHECK(!upper.final && upper.bits1 == 10 && upper.bits2 == 0);
    CHECK(end.final && end.norm1 == 1 && end.norm2 == 0 && end.bits1 == 10 && end.bits2 == 0);
    near(centre.norm1, std::sqrt(.5));
    near(lower.norm1, upper.norm2);
    near(lower.norm2, upper.norm1);
    near(lower.norm1 / lower.norm2, std::exp2(-2611. / 2048.));

    // Same Q=4 codes and gains. In component mode the two 4-bin
    // vectors have three free dimensions each, so delta rounds to ±4.
    Bits component(bytes);
    const auto low = partition(component, 13, 8, 3, Partition::component);
    const auto middle = partition(component, 13, 8, 3, Partition::component);
    const auto high = partition(component, 13, 8, 3, Partition::component);
    CHECK(component.used() == 7 && low.bits1 == 4 && low.bits2 == 7);
    CHECK(middle.bits1 == 6 && middle.bits2 == 5);
    CHECK(high.bits1 == 7 && high.bits2 == 3);
    CHECK(low.norm1 == lower.norm1 && low.norm2 == lower.norm2);
    CHECK(high.norm1 == upper.norm1 && high.norm2 == upper.norm2);

    // A full split, Q=90 and midpoint index 45. The two 4-bin branches
    // receive 18 and 17 bits. Rank zero places all pulses on the first
    // bin of each half, leaving a single sign per branch.
    const std::uint8_t equal[]{0b10100100, 0, 0b00000100, 0, 0};
    Bits encoded(equal);
    Stream stream;
    std::array<float, 8> x;
    read_vector(encoded, stream, 0, 42, 42, 1, 1, x);
    CHECK(encoded.used() == 36);
    near(x[0], -std::sqrt(.5));
    near(x[4], std::sqrt(.5));
    near(energy(x), 1);

    // Two endpoint splits direct the entire budget first to the right
    // half and then to its left half. Last leaf caps at K=128 or K=256.
    const std::uint8_t nested[]{0, 255, 0x80, 0, 0, 0, 0, 0, 0};
    for (bool high : {false, true}) {
        stream.highres = high;
        Bits leaf(nested);
        read_vector(leaf, stream, 0, 68, 68, 1, 1, x);
        CHECK(leaf.used() == (high ? 26u : 25u));
        CHECK(x[4] == 1 && energy(x) == 1);
    }
}

void one_sided_splits() {
    const double larger_share = 1 / (1 + std::exp2(-1659. / 1024));
    // Q=6, ranks 4 and 2. The smaller half gets 0 or 1 bit. The
    // larger spends 37 on rank 92501760 and ten positive signs, too
    // little surplus for rebalancing. Its pulses occupy bins 14..23.
    for (bool first : {true, false}) {
        const std::uint8_t bytes[]{std::uint8_t(first ? 0xbf : 0x7f), 0xfc, 0x61, 0xc0, 0, 0};
        for (bool shf : {false, true}) {
            Stream s;
            s.short_frame = true;
            s.shf = shf;
            Bits bits(bytes);
            std::array<float, 48> x;
            read_vector(bits, s, 15, 42, 42, 8, 1, x);
            CHECK(bits.used() == 40);
            const auto pulses = std::span(x).subspan(first ? 0 : 24, 24);
            const auto other = std::span(x).subspan(first ? 24 : 0, 24);
            const double share = shf ? larger_share : 1;
            CHECK(energy(pulses.first(14)) == 0);
            for (auto v : pulses.last(10)) near(v, std::sqrt(share / 10));
            for (auto v : other) near(std::abs(v), std::sqrt((1 - share) / 24));
        }
    }

    // Rank zero saves enough bits for a pulse in the second half
    // after rebalancing, despite its initial allocation of zero.
    Stream s;
    const std::uint8_t zero_rank[]{0xa0, 0, 0, 0, 0, 0};
    Bits balanced(zero_rank);
    std::array<float, 48> y;
    read_vector(balanced, s, 15, 42, 42, 1, 1, y);
    near(y[0], std::sqrt(larger_share));
    near(y[24], std::sqrt(1 - larger_share));

    // Q=8, midpoint: each 48-bin half gets 42 bits and half the
    // energy. Only the first contains a non-endpoint with a silent
    // child. Restoring the gain at the root would change this ratio.
    const std::uint8_t nested[]{0x97, 0xff, 0xe3, 0x64, 0x20, 0x07, 0xff, 0xe3, 0x0e, 0, 0};
    Bits bits(nested);
    std::array<float, 96> x;
    read_vector(bits, s, 18, 87, 87, 1, .5f, x);
    CHECK(bits.used() == 85);
    near(energy(std::span(x).first(48)), .125);
    near(energy(std::span(x).last(48)), .125);
}

void centered_order() {
    // Q=90. Ranks 17 and 18 sit nine steps either side of 45 in
    // Table 8-22. Both fit six bits; Table 10-19 gives beta = ±951.
    const std::uint8_t pair[]{0b01000101, 0b00100000};
    Bits bits(pair);
    const auto upper = partition(bits, 42, 8, 3, Partition::centered);
    const auto lower = partition(bits, 42, 8, 3, Partition::centered);
    CHECK(bits.used() == 12);
    CHECK(upper.bits1 == 19 && upper.bits2 == 17);
    CHECK(lower.bits1 == 18 && lower.bits2 == 18);
    near(upper.norm1 / upper.norm2, std::exp2(951. / 2048));
    near(lower.norm1, upper.norm2);

    // The final two ranks land on opposite endpoints.
    const std::uint8_t ends[]{0b11111101, 0b11111100};
    Bits edge(ends);
    const auto left = partition(edge, 42, 8, 3, Partition::centered);
    const auto right = partition(edge, 42, 8, 3, Partition::centered);
    CHECK(edge.used() == 14);
    CHECK(left.final && left.bits1 == 35 && left.norm1 == 1 && left.norm2 == 0);
    CHECK(right.final && right.bits2 == 35 && right.norm2 == 1 && right.norm1 == 0);

    // Keep the same eight bins and one band block. The frame's MDCT
    // mode and precision select the order before any time reshaping.
    const std::uint8_t zero[6]{};
    Stream s;
    s.options.partition = Partition::centered;
    for (bool high : {false, true}) {
        for (bool short_frame : {false, true}) {
            s.highres = high;
            s.short_frame = short_frame;
            Bits rank(zero);
            std::array<float, 8> x;
            read_vector(rank, s, 0, 42, 42, 1, 1, x);
            near(energy(std::span(x).first(4)), high || short_frame ? 0 : .5);
            near(energy(x), 1);
        }
    }
}

void slot_order() {
    // Rank zero at the two-block root selects the right half. Its single
    // block splits equally in either window. High resolution keeps rank
    // zero as a right endpoint at both depths.
    const std::uint8_t zero[9]{};
    Stream s;
    s.options.partition = Partition::slot;
    for (bool high : {false, true}) {
        for (bool short_frame : {false, true}) {
            s.highres = high;
            s.short_frame = short_frame;
            Bits bits(zero);
            std::array<float, 8> x;
            read_vector(bits, s, 0, 68, 68, 2, 1, x);
            near(x[4], high ? 0 : std::sqrt(.5));
            near(x[6], high ? 1 : std::sqrt(.5));
            near(energy(x), 1);
        }
    }
}

void sparse_bands() {
    Stream stream;
    std::array<float, 32> x;
    const std::uint8_t one[]{0};
    for (auto band : {11u, 15u}) {
        std::array<float, 48> y;
        auto data = std::span(y).first(band == 11 ? 32 : 48);
        for (unsigned level = 0; level <= 3; ++level) {
            stream.conditioning = level;
            Bits bits(one);
            read_vector(bits, stream, band, 7, 8, 8, 1, data);
            CHECK(bits.used() == 6);
            near(energy(data.first(data.size() / 8)), 1);
            CHECK(energy(data.subspan(data.size() / 8)) == 0);
            if (level == 0) CHECK(data[0] == 1);
            else CHECK(std::abs(data[0]) < 1);
        }
    }
    Bits empty({});
    x.fill(2);
    read_vector(empty, stream, 11, 0, 0, 1, 1, x);
    CHECK(energy(x) == 0);
    stream.shf = true;
    auto snapshot = stream;
    read_vector(empty, stream, 11, 0, 0, 1, 1, x);
    for (auto v : x) near(std::abs(v), std::sqrt(1. / 32));
    std::array<float, 32> y;
    read_vector(empty, snapshot, 11, 0, 0, 1, 1, y);
    CHECK(x == y);
    read_vector(empty, stream, 11, 0, 0, 1, 1, y);
    CHECK(x != y);
}

void budgets(Partition mode) {
    // Exercise the hard bit limit at every split depth, on both band maps.
    Stream stream;
    stream.shf = true;
    stream.options.partition = mode;
    std::array<float, 208> out;
    std::array<std::uint8_t, 128> bytes;
    for (auto rate : {44100u, 48000u}) {
        stream.rate = rate;
        const auto& config = tables::bands(rate);
        for (bool high : {false, true}) {
            stream.highres = high;
            for (unsigned i = 0; i < 22; ++i) {
                const auto n = config.size[i];
                if (i && n == config.size[i - 1]) continue;
                auto values = std::span(out).first(n);
                for (unsigned limit = 0; limit <= config.alloc_max[i]; ++limit) {
                    bytes.fill(static_cast<std::uint8_t>((limit % 3) * 0x55u));
                    Bits bits(bytes);
                    read_vector(bits, stream, i, limit + 1, limit, 1, 1, values);
                    CHECK(bits.used() <= limit);
                    near(energy(values), 1);
                }
            }
        }
    }
}
} // namespace

int main() {
    pairs();
    large_index();
    splits();
    one_sided_splits();
    centered_order();
    slot_order();
    sparse_bands();
    budgets(Partition::joint);
    budgets(Partition::component);
    budgets(Partition::centered);
}
