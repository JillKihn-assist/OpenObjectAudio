// SPDX-License-Identifier: Apache-2.0
#include "asf.hpp"

#include <ooa/bit_reader.hpp>
#include <ooa_ac4_asf.hpp>

#include <algorithm>
#include <array>
#include <cmath>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

// TS 103 190-1 tables 83, 84, 99 and B.1. The transform precedes resampling.
struct Block { unsigned length, bands; };

Block long_block(unsigned rate_index) {
    switch (rate_index) {
    case 0: case 1: return {1920, 61};
    case 2: case 13: return {2048, 63};
    case 3: case 4: return {1536, 55};
    default: throw "unsupported AC-4 ASF frame length"sv;
    }
}

// Table B.4. The three block lengths share the same band boundaries up
// to their respective Nyquist limits. Every band spans whole quads.
constexpr unsigned offset(unsigned band) {
    if (band <= 11) return 4 * band;
    if (band <= 21) return 44 + 8 * (band - 11);
    if (band >= 42) return 704 + 64 * (band - 42);
    constexpr unsigned middle[]{136, 148, 160, 172, 188, 204, 220, 240, 260, 284,
                                308, 336, 364, 396, 432, 468, 508, 552, 600, 652};
    return middle[band - 22];
}

class Payload {
    BitReader bits;

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated AC-4 ASF data"sv;
        return static_cast<unsigned>(value);
    }

    int symbol(unsigned book) {
        int node = static_cast<int>(asf::roots[book]);
        do {
            node = asf::tree[node][read(1)];
        } while (node >= 0);
        return -1 - node;
    }

    // §5.1.2.2. A 12-bit suffix gives the largest permitted magnitude, 8191.
    int extension() {
        unsigned width = 4;
        while (read(1))
            if (++width > 12) throw "invalid AC-4 ASF spectral magnitude"sv;
        return static_cast<int>((1U << width) + read(width));
    }

    // Tables A.2–A.12, A.14 and A.15. The symbol is a base-radix
    // integer. Unsigned tuples carry all sign bits before any escapes.
    void spectrum(unsigned book, std::span<double> lines) {
        constexpr int radix[]{0, 3, 3, 3, 3, 9, 9, 8, 8, 13, 13, 17};
        constexpr int bias[]{0, 1, 1, 0, 0, 4, 4, 0, 0, 0, 0, 0};
        const unsigned dim = book <= 4 ? 4 : 2;
        for (; !lines.empty(); lines = lines.subspan(dim)) {
            auto index = symbol(book);
            auto tuple = lines.first(dim);
            for (unsigned i = dim; i > 0; --i) {
                tuple[i - 1] = index % radix[book] - bias[book];
                index /= radix[book];
            }
            if (!bias[book]) {
                for (auto& q : tuple)
                    if (q != 0 && read(1)) q = -q;
            }
            if (book == 11) {
                for (auto& q : tuple)
                    if (std::abs(q) == 16) q = std::copysign(extension(), q);
            }
        }
    }

public:
    explicit Payload(std::span<const std::uint8_t> bytes) : bits(bytes) {}

    AsfSpectrum decode(Block block) {
        // Tables 20, 21, 37 and 38. Long blocks have one window group.
        if (read(1)) throw "unsupported AC-4 mono A-SPX"sv;
        if (read(1)) throw "unsupported AC-4 speech frontend"sv;
        if (!read(1)) throw "unsupported AC-4 ASF partial blocks"sv;
        const auto bands = read(6);
        if (bands > block.bands) throw "invalid AC-4 ASF band count"sv;

        // Table 39. Each section codes one or more bands, with an
        // additional length field after every all-ones increment.
        std::array<unsigned, 63> books{};
        for (unsigned start = 0; start < bands;) {
            const auto book = read(4);
            if (book > 11) throw "reserved AC-4 ASF codebook"sv;
            unsigned count = 1, increment;
            do {
                increment = read(5);
                count += increment;
                if (count > bands - start) throw "invalid AC-4 ASF section length"sv;
            } while (increment == 31);
            std::fill_n(books.begin() + start, count, book);
            start += count;
        }

        AsfSpectrum result;
        result.lines.resize(block.length);
        const auto band_lines = [&](unsigned band) {
            const auto begin = offset(band);
            return std::span(result.lines).subspan(begin, offset(band + 1) - begin);
        };
        for (unsigned i = 0; i < bands; ++i)
            if (books[i]) spectrum(books[i], band_lines(i));

        // §5.1.3. Only nonzero bands advance the differential scale factor.
        int scale = static_cast<int>(read(8));
        bool first = true;
        for (unsigned i = 0; i < bands; ++i) {
            auto lines = band_lines(i);
            if (std::all_of(lines.begin(), lines.end(), [](double q) { return q == 0; })) continue;
            if (!first) {
                scale += symbol(0) - 60;
                if (scale < 0 || scale > 255) throw "invalid AC-4 ASF scale factor"sv;
            }
            first = false;
            const auto gain = std::exp2(0.25 * (scale - 100));
            for (auto& q : lines) q *= std::cbrt(std::abs(q)) * gain;
        }
        if (read(1)) throw "unsupported AC-4 ASF noise fill"sv;
        result.max_sfb = bands;
        result.consumed_bits = bits.position();
        return result;
    }
};
} // namespace

AsfSpectrum decode_mono_asf(const Ac4Frame& frame, const Ac4Audio& audio,
                            std::span<const std::uint8_t> audio_data) try {
    if (audio.channel_mode != 0 || audio.substream_version != 0)
        return {.error = "expected an AC-4 Part 1 mono substream"};
    if (audio.sample_rate != frame.sample_rate || audio.hsf_substream)
        return {.error = "unsupported AC-4 ASF sampling frequency extension"};
    return Payload(audio_data).decode(long_block(frame.frame_rate_index));
} catch (std::string_view error) {
    return {.error = error};
}

} // namespace ooa::ac4
