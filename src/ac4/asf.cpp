// SPDX-License-Identifier: Apache-2.0
#include "asf.hpp"
#include "frame_clock.hpp"

#include <ooa/bit_reader.hpp>
#include <ooa_ac4_asf.hpp>

#include <algorithm>
#include <array>
#include <cmath>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

constexpr unsigned max_bands = 63;

// TS 103 190-1 tables 99, 103 and B.1. The transform precedes resampling.
struct Block {
    unsigned length, bands, transf_length;
    unsigned offset(unsigned band) const;
};

Block full_block(unsigned rate_index) {
    const auto length = internal_samples(rate_index);
    switch (length) {
    case 2048: return {length, max_bands, 4};
    case 1920: return {length, 61, 4};
    case 1536: return {length, 55, 4};
    case 1024: case 960: return {length, 49, 3};
    case 768: return {length, 43, 3};
    case 512: return {length, 36, 2};
    case 384: return {length, 33, 2};
    default: throw "unsupported AC-4 ASF frame length"sv;
    }
}

// Tables B.4–B.6. Within each family the interior boundaries coincide.
// The final band reaches Nyquist and can have a different width.
unsigned Block::offset(unsigned band) const {
    if (band == bands) return length;
    if (transf_length == 2) {
        if (band <= 15) return 4 * band;
        if (band <= 20) return 60 + 8 * (band - 15);
        if (band <= 24) return 100 + 12 * (band - 20);
        if (band >= 28) return 236 + 32 * (band - 28);
        constexpr unsigned middle[]{164, 184, 208};
        return middle[band - 25];
    }
    if (transf_length == 3) {
        if (band <= 10) return 4 * band;
        if (band <= 17) return 40 + 8 * (band - 10);
        if (band <= 21) return 96 + 12 * (band - 17);
        if (band >= 29) return 320 + 32 * (band - 29);
        constexpr unsigned middle[]{160, 176, 196, 216, 240, 264, 292};
        return middle[band - 22];
    }
    if (band <= 11) return 4 * band;
    if (band <= 21) return 44 + 8 * (band - 11);
    if (band >= 42) return 704 + 64 * (band - 42);
    constexpr unsigned middle[]{136, 148, 160, 172, 188, 204, 220, 240, 260, 284,
                                308, 336, 364, 396, 432, 468, 508, 552, 600, 652};
    return middle[band - 22];
}

struct StereoBand {
    bool enabled{};
    double gain{}; // Mid-to-side prediction gain, zero for ordinary M/S.
};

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

    // Tables 21, 23, 37, 38, 106 and 110. A single full block uses six
    // max_sfb bits and no grouping bits. Shared sf_info implies ASF.
    unsigned sf_info(Block block, bool shared) {
        if (!shared && read(1)) throw "unsupported AC-4 speech frontend"sv;
        if (block.length >= 1536) {
            if (!read(1)) throw "unsupported AC-4 ASF partial blocks"sv;
        } else {
            const auto transform = read(2);
            if (transform > block.transf_length) throw "reserved AC-4 ASF transform length"sv;
            if (transform < block.transf_length) throw "unsupported AC-4 ASF partial blocks"sv;
        }
        const auto bands = read(6);
        if (bands > block.bands) throw "invalid AC-4 ASF band count"sv;
        return bands;
    }

    // Tables 47, 48 and 114. One long window group has frequency deltas only.
    void chparam_info(std::span<StereoBand> bands) {
        const auto mode = read(2);
        if (mode == 0) return;
        if (mode != 3) {
            for (auto& band : bands) band.enabled = mode == 2 || read(1);
            return;
        }

        const bool all = read(1);
        for (std::size_t i = 0; i < bands.size(); i += 2)
            bands[i].enabled = all || read(1);

        // §5.3.2 predicts from the preceding pair. V1.2.1 p.167 explicitly
        // sets alpha_q to zero for an unused pair, omitted in V1.4.1.
        int alpha = 0;
        for (std::size_t i = 0; i < bands.size(); i += 2) {
            alpha = bands[i].enabled ? alpha + symbol(0) - 60 : 0;
            bands[i].gain = 0.1 * alpha;
            if (i + 1 < bands.size()) bands[i + 1] = bands[i];
        }
    }

    void sf_data(Block block, unsigned bands, std::span<double> coefficients) {
        // Table 39. Each section codes one or more bands, with an
        // additional length field after every all-ones increment.
        const unsigned section_bits = block.transf_length <= 2 ? 3 : 5;
        const unsigned escape = (1u << section_bits) - 1;
        std::array<unsigned, max_bands> books{};
        for (unsigned start = 0; start < bands;) {
            const auto book = read(4);
            if (book > 11) throw "reserved AC-4 ASF codebook"sv;
            unsigned count = 1, increment;
            do {
                increment = read(section_bits);
                count += increment;
                if (count > bands - start) throw "invalid AC-4 ASF section length"sv;
            } while (increment == escape);
            std::fill_n(books.begin() + start, count, book);
            start += count;
        }

        const auto band_lines = [&](unsigned band) {
            const auto begin = block.offset(band);
            return coefficients.subspan(begin, block.offset(band + 1) - begin);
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
    }

public:
    explicit Payload(std::span<const std::uint8_t> bytes) : bits(bytes) {}

    AsfSpectrum decode(Block block, bool stereo) {
        // Tables 20–23. Even independent tracks carry both headers before sf_data.
        if (read(stereo ? 2 : 1))
            throw stereo ? "unsupported AC-4 stereo A-SPX"sv : "unsupported AC-4 mono A-SPX"sv;
        const bool shared = stereo && read(1);
        AsfSpectrum result;
        std::array<StereoBand, max_bands> params{};
        result.max_sfb[0] = sf_info(block, shared);
        if (shared) {
            result.max_sfb[1] = result.max_sfb[0];
            chparam_info(std::span(params).first(result.max_sfb[0]));
        } else if (stereo) {
            result.max_sfb[1] = sf_info(block, false);
        }
        for (unsigned ch = 0; ch < (stereo ? 2u : 1u); ++ch) {
            result.lines[ch].resize(block.length);
            sf_data(block, result.max_sfb[ch], result.lines[ch]);
        }

        // §§5.3.3.2 and 5.3.4.1. Apply the matrix to the scaled tracks.
        if (shared) {
            auto& [left, right] = result.lines;
            for (unsigned b = 0; b < result.max_sfb[0]; ++b) {
                if (!params[b].enabled) continue;
                const auto gain = params[b].gain;
                const auto end = block.offset(b + 1);
                for (unsigned i = block.offset(b); i < end; ++i) {
                    const auto mid = left[i], residual = right[i];
                    left[i] = (1 + gain) * mid + residual;
                    right[i] = (1 - gain) * mid - residual;
                }
            }
        }
        result.consumed_bits = bits.position();
        return result;
    }
};
} // namespace

AsfSpectrum decode_asf(const Ac4Frame& frame, const Ac4Audio& audio,
                       std::span<const std::uint8_t> audio_data) try {
    if ((audio.channel_mode != 0 && audio.channel_mode != 1) || audio.substream_version != 0)
        return {.error = "expected an AC-4 Part 1 mono or stereo substream"};
    if (audio.sample_rate != frame.sample_rate || audio.hsf_substream)
        return {.error = "unsupported AC-4 ASF sampling frequency extension"};
    return Payload(audio_data).decode(full_block(frame.frame_rate_index), audio.channel_mode == 1);
} catch (std::string_view error) {
    return {.error = error};
}

} // namespace ooa::ac4
