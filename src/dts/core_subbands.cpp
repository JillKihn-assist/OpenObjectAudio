// SPDX-License-Identifier: Apache-2.0
#include "core_subbands.hpp"
#include "core_huffman.hpp"
#include "crc.hpp"

#include <ooa/bit_reader.hpp>
#include <ooa_dts_tables.hpp>
#ifdef OOA_HAVE_DTS_VQ
#include <ooa_dts_vq.hpp>
#endif

#include <algorithm>
#include <bit>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;

// TS 102 114 Tables 5-11/12. FSIZE includes the extension. Only look
// beyond the last primary DSYNC: sample bits can mimic an entire header.
void check_extension(const DtsFrame& frame, std::span<const std::uint8_t> bytes, std::size_t primary_end) {
    unsigned sync;
    switch (frame.extension_id) {
    case 0: sync = 0x5a5a5a5a; break; // XCH
    case 2: sync = 0x1d95f262; break; // X96
    case 6: sync = 0x47004a03; break; // XXCH
    default: throw "unsupported_dts_core_extension"sv;
    }
    // In 14-bit transport a 32-bit sync must also start on a 28-bit
    // boundary. Both alignments are satisfied every 28 unpacked bytes.
    const bool packed = frame.packing == DtsPacking::be14 || frame.packing == DtsPacking::le14;
    const unsigned alignment = packed ? 28 : 4;
    const auto start = (primary_end + alignment - 1) / alignment * alignment;
    for (std::size_t pos = start; pos + 6 <= bytes.size(); pos += alignment) {
        const auto tail = bytes.subspan(pos);
        const auto word = (unsigned{tail[0]} << 24) | (unsigned{tail[1]} << 16) |
                          (unsigned{tail[2]} << 8) | tail[3];
        if (word != sync) continue;
        const unsigned fields = (unsigned{tail[4]} << 8) | tail[5];
        if (frame.extension_id == 0) {
            // §6.4.2 also permits the legacy distance without the +1.
            const unsigned size = fields >> 6;
            if (size >= 95 && (tail.size() == size + 1 || tail.size() == size)) return;
        } else if (frame.extension_id == 2) {
            const unsigned size = (fields >> 4) + 1; // §6.2.4.2
            if (size >= 96 && tail.size() == size) return;
        } else {
            // Table 6-21. XXCH identifies its start by a protected
            // header rather than a distance to the end of the frame.
            const unsigned size = (fields >> 10) + 1;
            if (size >= 10 && size < tail.size() && valid_crc(tail.subspan(4, size - 4))) return;
        }
    }
    throw "invalid_dts_core_extension_boundary"sv;
}

// TS 102 114 Table 5-4. The transmitted order also defines the number
// of primary channels in the coding header. LFE is coded separately.
std::span<const SpeakerRole> primary_order(unsigned mode) {
    using enum SpeakerRole;
    static constexpr SpeakerRole stereo[]{front_left, front_right};
    static constexpr SpeakerRole front[]{centre, front_left, front_right};
    static constexpr SpeakerRole rear[]{centre, front_left, front_right, back_centre};
    static constexpr SpeakerRole surround[]{centre, front_left, front_right, surround_left, surround_right};
    switch (mode) {
    case 0: return std::span(front).first<1>();
    case 2: case 3: case 4: return stereo;
    case 5: return front;
    case 6: return std::span(rear).subspan<1>();
    case 7: return rear;
    case 8: return std::span(surround).subspan<1>();
    case 9: return surround;
    default: throw "unsupported_dts_core_arrangement"sv;
    }
}

struct Fields {
    BitReader bits;

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated_dts_core_data"sv;
        return static_cast<unsigned>(value);
    }

    int linear(unsigned width) {
        const auto sign = 1U << (width - 1);
        return static_cast<int>(read(width) ^ sign) - static_cast<int>(sign);
    }

    unsigned book() {
        const auto code = read(3);
        if (code == 7) throw "invalid_dts_core_codebook"sv;
        return code;
    }
};

std::int32_t clip(std::int64_t value) {
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(value, -8388608, 8388607));
}

// TS 102 114 Tables 5-21, 5-26 and 5-27. The last selector of each
// width uses either a four-sample block or straight two's complement.
constexpr unsigned levels[]{0, 3, 5, 7, 9, 13, 17, 25, 33, 65, 129};
constexpr unsigned widths[]{0, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3};

struct Codebook {
    unsigned selector{};
    int adjustment{}; // Q4, present only for Huffman-coded samples.
};

struct Band {
    unsigned allocation{}, transition{};
    int scale[2]{};
#ifdef OOA_HAVE_DTS_VQ
    const std::int16_t* predictor{};
#endif
};

struct Channel {
    unsigned count{}, vq_start{}, source{}, transient_book{}, scale_book{}, allocation_book{}, joint_book{};
    std::array<Codebook, 11> books{};
    std::array<Band, 32> data{};
    std::array<int, 32> joint{};

    std::span<Band> scalar_bands() { return std::span(data).first(vq_start); }
};

void read_channels(Fields& bits, std::span<Channel> channels) {
    for (auto& ch : channels) {
        ch.count = bits.read(5) + 2;
        if (ch.count > 32) throw "invalid_dts_core_subbands"sv;
    }
    for (auto& ch : channels) {
        ch.vq_start = bits.read(5) + 1;
        if (ch.vq_start > ch.count) throw "invalid_dts_core_vq_start"sv;
#ifndef OOA_HAVE_DTS_VQ
        if (ch.vq_start < ch.count) throw "unsupported_dts_core_high_frequency_vq"sv;
#endif
    }
    for (unsigned i = 0; i < channels.size(); ++i) {
        auto& ch = channels[i];
        ch.source = bits.read(3); // JOINX is one-based and references an earlier channel.
        if (ch.source > i || (ch.source && channels[ch.source - 1].count <= ch.count))
            throw "invalid_dts_core_joint_source"sv;
    }
    for (auto& ch : channels) ch.transient_book = bits.read(2);
    for (auto& ch : channels) ch.scale_book = bits.book();
    for (auto& ch : channels) ch.allocation_book = bits.book();
    for (unsigned a = 1; a <= 10; ++a)
        for (auto& ch : channels)
            ch.books[a].selector = bits.read(widths[a]);
    constexpr int adjustment[]{16, 18, 20, 23};
    for (unsigned a = 1; a <= 10; ++a) {
        for (auto& ch : channels) {
            auto& book = ch.books[a];
            if (book.selector < (1U << widths[a]) - 1)
                book.adjustment = adjustment[bits.read(2)];
        }
    }
}

// Table 5-28. Only the primary Huffman scale factors accumulate deltas.
// Joint intensity indices use a fresh bias of 64 for every source band.
int scale_code(Fields& bits, unsigned book, int previous) {
    return book < 5 ? previous + core::scale_huffman(bits, book)
                    : static_cast<int>(bits.read(book + 1));
}

void read_side_info(Fields& bits, std::span<Channel> channels, unsigned groups) {
#ifdef OOA_HAVE_DTS_VQ
    // Table 5-28. All PMODE fields precede the first predictor index.
    std::array<unsigned, 5> modes{};
    for (unsigned i = 0; i < channels.size(); ++i) modes[i] = bits.read(channels[i].count);
    for (unsigned i = 0; i < channels.size(); ++i) {
        auto& ch = channels[i];
        for (unsigned n = 0; n < ch.count; ++n) {
            const auto predicted = modes[i] & (1U << (ch.count - 1 - n));
            ch.data[n].predictor = predicted ? tables::adpcm[bits.read(12)] : nullptr;
        }
    }
#else
    for (const auto& ch : channels)
        if (bits.read(ch.count)) throw "unsupported_dts_core_adpcm"sv;
#endif
    for (auto& ch : channels) {
        const auto book = ch.allocation_book;
        for (auto& band : ch.scalar_bands()) {
            band.allocation = book < 5 ? static_cast<unsigned>(core::huffman(bits, 12, book))
                                       : bits.read(book - 1);
            if (band.allocation > 26) throw "invalid_dts_core_allocation"sv;
        }
    }
    for (auto& ch : channels) {
        for (auto& band : ch.scalar_bands()) {
            band.transition = groups > 1 && band.allocation
                ? static_cast<unsigned>(core::huffman(bits, 4, ch.transient_book)) : 0;
            if (band.transition >= groups) throw "invalid_dts_core_transition"sv;
        }
    }
    for (auto& ch : channels) {
        const std::span<const int> scales = ch.scale_book == 6
            ? std::span<const int>(tables::scale7) : std::span<const int>(tables::scale6);
        int index{};
        for (unsigned n = 0; n < ch.count; ++n) {
            auto& band = ch.data[n];
            if (n < ch.vq_start && !band.allocation) continue;
            for (unsigned i = 0; i < (band.transition ? 2U : 1U); ++i) {
                index = scale_code(bits, ch.scale_book, index);
                if (static_cast<unsigned>(index) >= scales.size()) throw "invalid_dts_core_scale"sv;
                band.scale[i] = scales[static_cast<unsigned>(index)];
            }
        }
    }
    for (auto& ch : channels)
        if (ch.source) ch.joint_book = bits.book();
    for (auto& ch : channels) {
        if (!ch.source) continue;
        for (unsigned n = ch.count; n < channels[ch.source - 1].count; ++n) {
            const auto index = 64 + scale_code(bits, ch.joint_book, 0);
            if (static_cast<unsigned>(index) >= tables::jointQ17.size())
                throw "invalid_dts_core_joint_scale"sv;
            ch.joint[n] = tables::jointQ17[static_cast<unsigned>(index)];
        }
    }
}

// §5.6. Apply the LFE step 0.035 in Q25, round the scale to Q4,
// then truncate the signed product before interpolation.
void read_lfe(Fields& bits, std::span<std::int32_t> samples) {
    for (auto& sample : samples) sample = bits.linear(8);
    const auto index = bits.read(8);
    if (index >= tables::scale7.size()) throw "invalid_dts_core_lfe_scale"sv;
    const auto gain = (std::int64_t{tables::scale7[index]} * 1174405 + (1 << 20)) >> 21;
    for (auto& sample : samples) sample = clip((sample * gain) >> 4);
}

// Table 5-29 and C.3.2. Each digit in a block code is a mid-tread
// quantizer index. Unused bit patterns leave a nonzero quotient.
std::array<int, 8> samples(Fields& bits, unsigned allocation, Codebook book) {
    std::array<int, 8> values;
    if (book.adjustment) {
        for (auto& value : values)
            value = core::huffman(bits, levels[allocation], book.selector);
    } else if (allocation <= 7) {
        const auto radix = levels[allocation];
        const auto width = static_cast<unsigned>(std::bit_width(radix * radix * radix * radix - 1));
        for (unsigned i = 0; i < 8; i += 4) {
            auto code = bits.read(width);
            for (unsigned j = 0; j < 4; ++j) {
                values[i + j] = static_cast<int>(code % radix) - static_cast<int>(radix / 2);
                code /= radix;
            }
            if (code) throw "invalid_dts_core_block_code"sv;
        }
    } else {
        for (auto& value : values) value = bits.linear(allocation - 3);
    }
    return values;
}

void read_group(Fields& bits, const Channel& ch, unsigned group, std::span<CoreBlock> blocks) {
    for (unsigned n = 0; n < ch.vq_start; ++n) {
        const auto& band = ch.data[n];
        const auto a = band.allocation;
        if (!a) continue;
        const auto book = a <= 10 ? ch.books[a] : Codebook{};
        const auto codes = samples(bits, a, book);
        auto scale = band.scale[band.transition && group >= band.transition];
        if (book.adjustment) scale = clip((scale * book.adjustment) >> 4);
        // D.2.1 gives a Q22 step. The fixed-point product retains 23
        // significant bits, down to zero fractional bits at large gains.
        auto gain = std::int64_t{scale} * tables::lossyStepQ22[a];
        const int digits = std::bit_width(static_cast<std::uint64_t>(gain));
        const auto drop = std::max(0, digits - 23);
        gain = (gain >> drop) << std::min(drop, 22);
        for (unsigned i = 0; i < 8; ++i)
            blocks[i][n] = clip((codes[i] * gain + (1 << 21)) >> 22);
    }
}

#ifdef OOA_HAVE_DTS_VQ
// Table 5-29 and D.10.2. A single Q4 vector covers all groups in this
// subframe. Short subframes consume only its initial 8, 16 or 24 samples.
void read_vectors(Fields& bits, const Channel& ch, std::span<CoreBlock> blocks) {
    for (unsigned n = ch.vq_start; n < ch.count; ++n) {
        const auto& vector = tables::highFreq[bits.read(10)];
        const auto scale = ch.data[n].scale[0];
        for (unsigned i = 0; i < blocks.size(); ++i)
            blocks[i][n] = clip((scale * vector[i] + 8) >> 4);
    }
}

// C.3.3 and D.10.1. The four most recent reconstructed samples are
// available even when the preceding subframe used no prediction.
void predict(const Channel& ch, std::span<CoreBlock> blocks, const std::array<CoreBlock, 4>& history) {
    for (unsigned n = 0; n < ch.count; ++n) {
        const auto* coefficients = ch.data[n].predictor;
        if (!coefficients) continue;
        for (unsigned i = 0; i < blocks.size(); ++i) {
            std::int64_t dot{};
            for (unsigned k = 0; k < 4; ++k) {
                const auto previous = i > k ? blocks[i - 1 - k][n] : history[3 + i - k][n];
                dot += std::int64_t{previous} * coefficients[k];
            }
            const auto prediction = clip((dot + 4096) >> 13);
            blocks[i][n] = clip(blocks[i][n] + prediction);
        }
    }
}
#endif

// C.3.4. The source still contains coded sum/difference at this stage.
void copy_joint(CoreBands& output, std::span<const Channel> channels, unsigned begin, unsigned end) {
    for (unsigned i = 0; i < channels.size(); ++i) {
        const auto& ch = channels[i];
        if (!ch.source) continue;
        const auto src = ch.source - 1;
        for (unsigned block = begin; block < end; ++block) {
            for (unsigned n = ch.count; n < channels[src].count; ++n) {
                const auto value = std::int64_t{output.channels[src][block][n]} * ch.joint[n];
                output.channels[i][block][n] = clip((value + (1 << 16)) >> 17);
            }
        }
    }
}

} // namespace

CoreBands CoreSubbands::decode(const DtsFrame& frame) {
    std::vector<std::uint8_t> bytes(frame.core_bytes);
    if (!unpack_dts_core(frame, bytes)) throw "invalid_dts_core_packing"sv;
    // §5.4.2. The variable part starts after HFLAG. Legacy CRC words
    // occupy space but their values are ignored (Tables 5-1, 5-21, 5-28).
    const bool crc = bytes[4] & 2, dynamic = bytes[9] & 8, sync_each = bytes[10] & 8;
    const unsigned offset_bytes = crc ? 13 : 11;
    Fields bits{BitReader(std::span(bytes).subspan(offset_bytes))};
    CoreBands output;
    output.perfect = bits.read(1);
    bits.read(6); // VERNUM, CHIST
    const auto pcm = bits.read(3);
    if (pcm == 4 || pcm == 7) throw "invalid_dts_core_resolution"sv;
    const auto mode = frame.audio_mode;
    output.roles = primary_order(mode);
    output.sum_front = bits.read(1) || mode == 3;
    output.sum_surround = bits.read(1);
    bits.read(4); // DIALNORM/UNSPEC, before any playback gain.
    if ((output.sum_front && mode < 2) || (output.sum_surround && mode < 8))
        throw "invalid_dts_core_pair"sv;
    const auto subframes = bits.read(4) + 1;
    const auto count = bits.read(3) + 1;
    if (count != output.roles.size()) throw "invalid_dts_core_channels"sv;
    std::array<Channel, 5> storage{};
    auto channels = std::span(storage).first(count);
    read_channels(bits, channels);
    if (crc) bits.read(16);
#ifdef OOA_HAVE_DTS_VQ
    if (!(bytes[10] & 1)) history_.clear(); // HFLAG governs inter-frame ADPCM history.
    history_.resize(count);
#endif
    output.channels.resize(count);
    for (auto& channel : output.channels) channel.resize(frame.blocks);
    output.lfe.resize(frame.blocks * frame.lfe / 4);
    unsigned start = 0;
    for (unsigned sf = 0; sf < subframes; ++sf) {
        const auto groups = bits.read(2) + 1;
        const auto end = start + groups * 8;
        if (bits.read(3) || end > frame.blocks) throw "invalid_dts_core_subframe"sv;
        read_side_info(bits, channels, groups);
        if (dynamic) bits.read(8); // RANGE, optional post-synthesis compression.
        if (crc) bits.read(16);
#ifdef OOA_HAVE_DTS_VQ
        for (unsigned i = 0; i < count; ++i)
            read_vectors(bits, channels[i], std::span(output.channels[i]).subspan(start, groups * 8));
#endif
        if (frame.lfe) {
            const auto offset = start * frame.lfe / 4;
            read_lfe(bits, std::span(output.lfe).subspan(offset, groups * 2 * frame.lfe));
        }
        for (unsigned group = 0; group < groups; ++group) {
            const auto offset = start + 8 * group;
            for (unsigned i = 0; i < count; ++i)
                read_group(bits, channels[i], group, std::span(output.channels[i]).subspan(offset, 8));
            if ((sync_each || group + 1 == groups) && bits.read(16) != 0xffff)
                throw "invalid_dts_core_dsync"sv;
        }
#ifdef OOA_HAVE_DTS_VQ
        for (unsigned i = 0; i < count; ++i)
            predict(channels[i], std::span(output.channels[i]).subspan(start, groups * 8), history_[i]);
#endif
        copy_joint(output, channels, start, end);
#ifdef OOA_HAVE_DTS_VQ
        // A jointly coded band can become independently predicted in the
        // next frame. Preserve its reconstructed values in the destination.
        for (unsigned i = 0; i < count; ++i)
            std::copy_n(output.channels[i].begin() + end - 4, 4, history_[i].begin());
#endif
        start = end;
    }
    if (start != frame.blocks) throw "invalid_dts_core_block_count"sv;
    if (frame.extension_present)
        check_extension(frame, bytes, offset_bytes + (bits.bits.position() + 7) / 8);
    return output;
}

} // namespace ooa::dts
