// SPDX-License-Identifier: Apache-2.0
#include "channels.hpp"
#include "filterbank.hpp"
#include "spectral.hpp"
#include "../../third_party/aac-lc/tables.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

namespace ooa::aac {
namespace {
using namespace std::string_view_literals;

void skip(BitReader& bits, unsigned width) {
    if (!bits.skip(width)) throw "truncated AAC-LC ancillary data"sv;
}

void data_stream(BitReader& bits) {
    skip(bits, 4); // element_instance_tag
    const bool align = read(bits);
    unsigned bytes = read(bits, 8);
    if (bytes == 255) bytes += read(bits, 8);
    if (align && !bits.align_to_byte()) throw "truncated AAC-LC alignment"sv;
    skip(bits, 8 * bytes);
}

// Skip the optional DRC metadata without consuming a following extension.
// IAMF receives the decoded programme at its original level.
void dynamic_range(BitReader& bits) {
    if (read(bits)) skip(bits, 8); // PCE tag and reserved bits
    if (read(bits)) {
        do {
            skip(bits, 7); // excluded channels
        } while (read(bits));
    }
    unsigned bands = 1;
    if (read(bits)) {
        bands += read(bits, 4);
        skip(bits, 4 + 8 * bands); // interpolation and band tops
    }
    if (read(bits)) skip(bits, 8); // programme reference level
    skip(bits, 8 * bands);
}

// ISO/IEC 14496-3 §4.4.2. Constrain extension_payload() to the FIL
// byte count, even when the element starts between byte boundaries.
void fill(BitReader& bits) {
    unsigned bytes = read(bits, 4);
    if (bytes == 15) bytes = 14 + read(bits, 8);
    auto payload = bits;
    if (!payload.limit(8 * bytes)) throw "truncated AAC-LC fill element"sv;
    skip(bits, 8 * bytes);
    while (payload.remaining_bits()) {
        switch (read(payload, 4)) {
        case 0: // EXT_FILL
            return;
        case 1: // EXT_FILL_DATA
            if (read(payload, 4)) throw "invalid AAC-LC fill nibble"sv;
            while (payload.remaining_bits())
                if (read(payload, 8) != 0xa5) throw "invalid AAC-LC fill byte"sv;
            return;
        case 2: { // EXT_DATA_ELEMENT
            if (read(payload, 4)) return; // Reserved version consumes the remainder.
            unsigned length = 0, part;
            do {
                part = read(payload, 8);
                length += part;
            } while (part == 255);
            skip(payload, length * 8);
            break;
        }
        case 11: // EXT_DYNAMIC_RANGE
            dynamic_range(payload);
            break;
        default:
            throw "unsupported AAC-LC extension"sv;
        }
    }
}

struct Stereo {
    unsigned mask{};
    std::array<bool, 8 * 15> used{}; // One flag per window group and scale-factor band.
};

// ISO/IEC 14496-26 §7.4.2.1. The in-band PCE carries metadata only.
// IAMF supplies the substream layout and the ASC supplies its sampling clock.
void program_config(BitReader& bits, unsigned rate) {
    skip(bits, 4); // element_instance_tag
    if (read(bits, 2) != 1 || read(bits, 4) != rate)
        throw "AAC-LC program configuration differs from the ASC"sv;
    const unsigned front = read(bits, 4), side = read(bits, 4), back = read(bits, 4);
    const unsigned lfe = read(bits, 2), data = read(bits, 3), coupling = read(bits, 4);
    if (read(bits)) skip(bits, 4); // mono mixdown
    if (read(bits)) skip(bits, 4); // stereo mixdown
    if (read(bits)) skip(bits, 3); // matrix mixdown and pseudo-surround flag
    // Each element has a four-bit tag. Main and coupling elements add a type bit.
    skip(bits, 5 * (front + side + back + coupling) + 4 * (lfe + data));
    if (!bits.align_to_byte()) throw "truncated AAC-LC alignment"sv;
    skip(bits, 8 * read(bits, 8)); // comment_field_data
}

void raw_block(BitReader bits, unsigned rate, std::span<Channel> channels, Stereo& stereo) {
    bool audio = false;
    for (;;) {
        const auto id = read(bits, 3);
        switch (id) {
        case 0: // SCE
        case 1: { // CPE
            if (audio || id + 1 != channels.size()) throw "unexpected AAC-LC channel element"sv;
            audio = true;
            skip(bits, 4); // element_instance_tag
            const bool common = id == 1 && read(bits);
            Windows windows;
            if (common) {
                windows = read_windows(bits, rate);
                stereo.mask = read(bits, 2);
                if (stereo.mask == 3) throw "reserved AAC-LC M/S mask"sv;
                if (stereo.mask == 1)
                    for (unsigned i = 0; i < windows.groups * windows.bands; ++i)
                        stereo.used[i] = read(bits);
            }
            for (unsigned c = 0; c < channels.size(); ++c)
                read_channel(bits, rate, common ? &windows : nullptr, c == 1, channels[c]);
            break;
        }
        case 4:
            data_stream(bits);
            break;
        case 5:
            if (bits.position() != 3) throw "AAC-LC PCE must be first"sv;
            program_config(bits, rate);
            break;
        case 6:
            fill(bits);
            break;
        case 7:
            if (!audio || !bits.align_to_byte() || bits.remaining_bits())
                throw "incomplete or extra AAC-LC block"sv;
            return;
        default:
            throw "unsupported AAC-LC element"sv;
        }
    }
}

// ISO/IEC 14496-3 §4.6.13. Normalize each transform's noise vector
// separately, including short transforms that share a scale factor.
void noise(std::span<double> lines, double amplitude, std::uint32_t& seed) {
    double energy = 0;
    for (auto& line : lines) {
        seed = 1664525u * seed + 1013904223u;
        line = static_cast<std::int32_t>(seed);
        energy += line * line;
    }
    const double gain = amplitude / std::sqrt(energy);
    for (auto& line : lines) line *= gain;
}

// Decode the left (or only) channel's noise first. With a common window
// the right channel can then reference the same lines for PNS or intensity.
void reconstruct(Channel& channel, Channel* left, const Stereo& stereo, std::uint32_t& seed) {
    const auto& w = channel.windows;
    unsigned base = 0;
    for (unsigned g = 0; g < w.groups; ++g) {
        for (unsigned sfb = 0; sfb < w.bands; ++sfb) {
            const unsigned index = g * w.bands + sfb;
            const auto [book, scale] = channel.bands[index];
            const bool ms = left && (stereo.mask == 2 || stereo.used[index]);
            if (!ms && book < 13) continue;
            const bool pns = book == 13;
            if (ms && pns != (left->bands[index].book == 13))
                throw "one-sided AAC-LC M/S noise substitution"sv;

            double gain{};
            if (pns) {
                // Correlated PNS shares the normalized left vector.
                const int reference = ms ? left->bands[index].scale : 0;
                gain = std::exp2(.25 * (scale - reference));
            } else if (book >= 14) {
                // §4.6.8.2.3. Only an explicit ms_used bit reverses intensity polarity.
                const bool invert = (book == 14) != stereo.used[index];
                gain = (invert ? -1. : 1.) * std::exp2(-.25 * scale);
            }

            const unsigned first = w.offsets[sfb], width = w.offsets[sfb + 1] - first;
            for (unsigned i = 0; i < w.group_length[g]; ++i) {
                const auto offset = base + i * w.length + first;
                auto lines = std::span(channel.spectrum).subspan(offset, width);
                if (pns && !ms) {
                    noise(lines, gain, seed);
                    continue;
                }
                auto other = std::span(left->spectrum).subspan(offset, width);
                if (book < 13) {
                    for (unsigned k = 0; k < width; ++k) {
                        const double mid = other[k], side = lines[k];
                        other[k] = mid + side;
                        lines[k] = mid - side;
                    }
                } else {
                    for (unsigned k = 0; k < width; ++k) lines[k] = gain * other[k];
                }
            }
        }
        base += w.group_length[g] * w.length;
    }
}

} // namespace

Decoder::Decoder(Filterbank& bank, unsigned rate, unsigned channels, unsigned substream)
    : bank_(bank), rate_index_(rate), overlap_(channels), seed_(0x1f2e3d4cu + substream * 0x9e3779b9u) {}

bool Decoder::decode(std::span<const std::uint8_t> au, std::span<float> planar) noexcept {
    // §4.5.3.1 covers the entire block, including ancillary and fill elements.
    if (au.size() > overlap_.size() * (6144 / 8) || planar.size() < overlap_.size() * long_bins) return false;
    std::array<Channel, 2> signals;
    auto channels = std::span(signals).first(overlap_.size());
    auto seed = seed_;
    try {
        Stereo stereo;
        raw_block(BitReader(au), rate_index_, channels, stereo);
        for (unsigned c = 0; c < channels.size(); ++c)
            reconstruct(channels[c], c ? &channels[0] : nullptr, stereo, seed);
    } catch (std::string_view) {
        return false;
    }

    for (unsigned c = 0; c < channels.size(); ++c) {
        auto& channel = channels[c];
        const auto& w = channel.windows;
        const auto limit = std::min(w.bands, tables::tns_max_bands(rate_index_, w.length == short_bins));
        channel.tns.apply(w.offsets, limit, channel.spectrum);
        bank_.synthesize(channel.spectrum, w.sequence, kbd_[c], w.kbd, overlap_[c],
                         planar.subspan(c * long_bins, long_bins));
        kbd_[c] = w.kbd;
    }
    seed_ = seed;
    return true;
}

} // namespace ooa::aac
