// SPDX-License-Identifier: Apache-2.0
#include "spectral.hpp"
#include "scalefactor.hpp"
#include "../../third_party/aac-lc/tables.hpp"

#include <algorithm>
#include <cmath>

namespace ooa::aac {
using namespace std::string_view_literals;

Windows read_windows(BitReader& bits, unsigned rate_index) {
    if (read(bits)) throw "reserved AAC-LC ics_info bit"sv;
    Windows w;
    w.sequence = static_cast<Sequence>(read(bits, 2));
    w.kbd = read(bits);
    const bool shorts = w.sequence == Sequence::eight_short;
    w.length = shorts ? short_bins : long_bins;
    w.offsets = tables::offsets(rate_index, shorts);
    w.bands = read(bits, shorts ? 4 : 6);
    if (w.bands >= w.offsets.size()) throw "invalid AAC-LC max_sfb"sv;
    w.group_length[0] = 1;
    if (shorts) {
        for (unsigned i = 1; i < 8; ++i) {
            if (!read(bits)) ++w.groups;
            ++w.group_length[w.groups - 1];
        }
    } else if (read(bits)) {
        throw "prediction in AAC-LC"sv;
    }
    return w;
}

namespace {

void sections(BitReader& bits, const Windows& w, std::span<Band> bands, bool allow_intensity) {
    const unsigned width = w.length == short_bins ? 3 : 5;
    const unsigned escape = (1u << width) - 1;
    for (unsigned g = 0; g < w.groups; ++g) {
        unsigned remaining = w.bands;
        while (remaining) {
            const unsigned book = read(bits, 4);
            if (book == 12) throw "reserved AAC-LC section codebook"sv;
            if (book >= 14 && !allow_intensity) throw "misplaced AAC-LC intensity stereo"sv;
            unsigned length = 0, increment;
            do {
                increment = read(bits, width);
                length += increment;
                if (length > remaining) throw "AAC-LC section crosses window group"sv;
            } while (increment == escape);
            if (!length) throw "empty AAC-LC section"sv;
            std::fill_n(bands.begin(), length, Band{book});
            bands = bands.subspan(length);
            remaining -= length;
        }
    }
}

void scales(BitReader& bits, std::span<Band> bands, int gain) {
    // The three DPCM histories span all groups. Limit the applied gains
    // to the scale-factor range, keeping the full differential history.
    int scale = gain, noise = gain - 90, position = 0;
    bool first_noise = true;
    for (auto& band : bands) {
        if (!band.book) continue;
        if (band.book == 13) {
            noise += first_noise ? static_cast<int>(read(bits, 9)) - 256 : scale_delta(bits, read);
            first_noise = false;
            band.scale = std::clamp(noise, -100, 155);
        } else if (band.book >= 14) {
            position += scale_delta(bits, read);
            band.scale = std::clamp(position, -155, 100);
        } else {
            scale += scale_delta(bits, read);
            if (scale < 0 || scale > 255) throw "invalid AAC-LC scale factor"sv;
            band.scale = scale;
        }
    }
}

struct Pulse {
    unsigned line, amplitude;
};

std::span<const Pulse> read_pulses(BitReader& bits, const Windows& w, std::array<Pulse, 4>& storage) {
    if (!read(bits)) return {};
    if (w.length == short_bins) throw "AAC-LC pulse in short window"sv;
    auto pulses = std::span(storage).first(read(bits, 2) + 1);
    const unsigned band = read(bits, 6);
    if (band + 1 >= w.offsets.size()) throw "invalid AAC-LC pulse_start_sfb"sv;
    unsigned line = w.offsets[band];
    for (auto& pulse : pulses) {
        line += read(bits, 5);
        if (line >= long_bins) throw "AAC-LC pulse outside spectrum"sv;
        pulse = {line, read(bits, 4)};
    }
    return pulses;
}

template<unsigned Id>
constexpr auto tree = prefix_tree<tables::codebook(Id).size()>([](unsigned i) {
    return tables::codebook(Id)[i];
});

// ISO/IEC 14496-3 §4.6.3. Lexicographic vectors use the final bin as
// the least significant digit. A zero bias means separate sign bits.
struct Codebook {
    std::span<const Branch> nodes;
    unsigned dimension, radix;
    int bias;
};
constexpr Codebook books[] = {
    {},
    {tree<1>,  4,  3, 1}, {tree<2>,  4,  3, 1},
    {tree<3>,  4,  3, 0}, {tree<4>,  4,  3, 0},
    {tree<5>,  2,  9, 4}, {tree<6>,  2,  9, 4},
    {tree<7>,  2,  8, 0}, {tree<8>,  2,  8, 0},
    {tree<9>,  2, 13, 0}, {tree<10>, 2, 13, 0},
    {tree<11>, 2, 17, 0},
};

unsigned escape_magnitude(BitReader& bits) {
    unsigned width = 4;
    while (read(bits))
        if (++width > 12) throw "AAC-LC escape exceeds 8191"sv;
    return (1u << width) | read(bits, width);
}

void vectors(BitReader& bits, unsigned id, std::span<double> lines) {
    const auto& book = books[id];
    while (!lines.empty()) {
        auto tuple = lines.first(book.dimension);
        unsigned index = symbol(bits, read, book.nodes);
        for (unsigned i = book.dimension; i > 0; --i) {
            tuple[i - 1] = static_cast<int>(index % book.radix) - book.bias;
            index /= book.radix;
        }
        if (!book.bias)
            for (auto& q : tuple)
                if (q != 0 && read(bits)) q = -q;
        // Both sign bits, when present, precede both escape words.
        if (id == 11)
            for (auto& q : tuple)
                if (std::abs(q) == 16) q = std::copysign(escape_magnitude(bits), q);
        lines = lines.subspan(book.dimension);
    }
}

void spectral_data(BitReader& bits, Channel& out, std::span<const Pulse> pulses) {
    const auto& w = out.windows;
    unsigned base = 0;
    for (unsigned g = 0; g < w.groups; ++g) {
        for (unsigned sfb = 0; sfb < w.bands; ++sfb) {
            const auto [book, scale] = out.bands[g * w.bands + sfb];
            if (!book || book > 11) continue;
            const double gain = std::exp2((scale - 100) * .25);
            const unsigned first = w.offsets[sfb], end = w.offsets[sfb + 1];
            // The bitstream interleaves short transforms within each band.
            for (unsigned i = 0; i < w.group_length[g]; ++i) {
                auto lines = std::span(out.spectrum).subspan(base + i * w.length + first, end - first);
                vectors(bits, book, lines);
                for (auto [line, amplitude] : pulses) {
                    if (line < first || line >= end) continue;
                    auto& q = lines[line - first];
                    q += q > 0 ? double(amplitude) : -double(amplitude);
                    if (std::abs(q) > 8191) throw "AAC-LC pulse exceeds 8191"sv;
                }
                for (auto& q : lines)
                    if (q != 0) q *= std::cbrt(std::abs(q)) * gain;
            }
        }
        base += w.group_length[g] * w.length;
    }
}

} // namespace

void read_channel(BitReader& bits, unsigned rate_index, const Windows* common, bool right, Channel& out) {
    const int gain = static_cast<int>(read(bits, 8));
    out = {};
    out.windows = common ? *common : read_windows(bits, rate_index);
    const auto& w = out.windows;
    auto bands = std::span(out.bands).first(w.groups * w.bands);
    sections(bits, w, bands, common && right);
    scales(bits, bands, gain);
    std::array<Pulse, 4> storage;
    const auto pulses = read_pulses(bits, w, storage);
    if (read(bits))
        out.tns.parse(bits, read, w.length == short_bins, static_cast<unsigned>(w.offsets.size() - 1),
                      Tns::Profile::aac_lc);
    if (read(bits)) throw "gain control in AAC-LC"sv;
    spectral_data(bits, out, pulses);
}

} // namespace ooa::aac
