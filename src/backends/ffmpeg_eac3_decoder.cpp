// SPDX-License-Identifier: Apache-2.0
#include "ffmpeg_eac3_decoder.hpp"
#include "eac3_regions.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/crc.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <numbers>
#include <utility>

namespace ooa {
namespace {

using Stage = Eac3DecodeStage;
using Status = Eac3DecodeStatus;

[[noreturn]] void fail(Status status, Stage stage, std::uint64_t source, int detail = 0,
                       std::optional<std::size_t> bit = {}) {
    throw Eac3DecodeDiagnostic{status, stage, detail, source, bit};
}

void check_ffmpeg(int result, Stage stage, std::uint64_t source) {
    if (result >= 0) return;
    Status status = Status::backend_error;
    if (result == AVERROR(ENOMEM)) status = Status::out_of_memory;
    if (result == AVERROR_INVALIDDATA) status = Status::corrupt_audio;
    if (result == AVERROR(ENOSYS) || result == AVERROR_PATCHWELCOME) status = Status::unsupported_audio_tool;
    fail(status, stage, source, result);
}

SpeakerRole speaker_role(AVChannel channel, std::uint64_t source) {
    switch (channel) {
    case AV_CHAN_FRONT_LEFT: return SpeakerRole::front_left;
    case AV_CHAN_FRONT_RIGHT: return SpeakerRole::front_right;
    case AV_CHAN_FRONT_CENTER: return SpeakerRole::centre;
    case AV_CHAN_LOW_FREQUENCY: return SpeakerRole::lfe;
    case AV_CHAN_SIDE_LEFT: return SpeakerRole::surround_left;
    case AV_CHAN_SIDE_RIGHT: return SpeakerRole::surround_right;
    case AV_CHAN_BACK_LEFT: return SpeakerRole::rear_left;
    case AV_CHAN_BACK_RIGHT: return SpeakerRole::rear_right;
    case AV_CHAN_BACK_CENTER: return SpeakerRole::back_centre;
    case AV_CHAN_FRONT_LEFT_OF_CENTER: return SpeakerRole::front_left_of_centre;
    case AV_CHAN_FRONT_RIGHT_OF_CENTER: return SpeakerRole::front_right_of_centre;
    case AV_CHAN_SURROUND_DIRECT_LEFT: return SpeakerRole::surround_direct_left;
    case AV_CHAN_SURROUND_DIRECT_RIGHT: return SpeakerRole::surround_direct_right;
    case AV_CHAN_WIDE_LEFT: return SpeakerRole::wide_left;
    case AV_CHAN_WIDE_RIGHT: return SpeakerRole::wide_right;
    case AV_CHAN_TOP_FRONT_CENTER: return SpeakerRole::top_front_centre;
    case AV_CHAN_TOP_SURROUND_LEFT: return SpeakerRole::top_surround_left;
    case AV_CHAN_TOP_SURROUND_RIGHT: return SpeakerRole::top_surround_right;
    case AV_CHAN_LOW_FREQUENCY_2: return SpeakerRole::lfe2;
    case AV_CHAN_TOP_SIDE_LEFT: return SpeakerRole::top_side_left;
    case AV_CHAN_TOP_SIDE_RIGHT: return SpeakerRole::top_side_right;
    case AV_CHAN_TOP_CENTER: return SpeakerRole::top_centre;
    case AV_CHAN_TOP_FRONT_LEFT: return SpeakerRole::top_front_left;
    case AV_CHAN_TOP_FRONT_RIGHT: return SpeakerRole::top_front_right;
    case AV_CHAN_TOP_BACK_LEFT: return SpeakerRole::top_rear_left;
    case AV_CHAN_TOP_BACK_RIGHT: return SpeakerRole::top_rear_right;
    default: fail(Status::unsupported_channel, Stage::audio_frame, source, channel);
    }
}

SurroundReference surround_reference(std::uint64_t mask) noexcept {
    constexpr auto overhead = AV_CH_TOP_FRONT_LEFT | AV_CH_TOP_FRONT_CENTER | AV_CH_TOP_FRONT_RIGHT |
                              AV_CH_TOP_SIDE_LEFT | AV_CH_TOP_CENTER | AV_CH_TOP_SIDE_RIGHT |
                              AV_CH_TOP_BACK_LEFT | AV_CH_TOP_BACK_CENTER | AV_CH_TOP_BACK_RIGHT |
                              AV_CH_TOP_SURROUND_LEFT | AV_CH_TOP_SURROUND_RIGHT;
    const auto horizontal = mask & ~(overhead | AV_CH_LOW_FREQUENCY | AV_CH_LOW_FREQUENCY_2);
    // OOA presents Ls/Rs at the side positions for the complete seven-channel
    // horizontal layer (TS 102 366 Annex I; BS.2051 system I).
    return horizontal == AV_CH_LAYOUT_7POINT0 ? SurroundReference::side_pair : SurroundReference::as_labelled;
}

// Append to a zero-initialized destination. All ranges refer to fields
// already bounded by the syntax parser.
void append_bits(std::uint8_t* out, std::size_t& pos, BitRange range) {
    auto bits = BitReader::from_range(range).value();
    while (bits.remaining_bits()) {
        const auto count = std::min(8 - pos % 8, bits.remaining_bits());
        std::uint64_t value{};
        (void)bits.read(static_cast<unsigned>(count), value);
        out[pos / 8] |= static_cast<std::uint8_t>(value << (8 - pos % 8 - count));
        pos += count;
    }
}

// TS 102 366 §6.10.1. CRC1 precedes its protected data. Walk the
// 0x8005 register back from a zero residue through the data and the
// sixteen check bits to obtain the word that belongs after the syncword.
void write_ac3_crc1(std::span<std::uint8_t> partition) noexcept {
    unsigned state = 0;
    partition[2] = partition[3] = 0;
    for (std::size_t i = partition.size(); i-- > 2;) {
        for (int bit = 0; bit < 8; ++bit) {
            const auto top = state & 1U;
            state = ((state ^ (top * 0x8005U)) >> 1) | (top << 15);
        }
        state ^= static_cast<unsigned>(partition[i]) << 8;
    }
    partition[2] = static_cast<std::uint8_t>(state >> 8);
    partition[3] = static_cast<std::uint8_t>(state);
}

void identify_containers(const NativeBlob& blob, Eac3DecodedRegion& region) {
    // Each container has a byte length, relative to the start of this field.
    std::size_t pos = 0;
    while (blob.bit_count - pos >= 16 && blob.bytes[pos / 8] == 0x58 && blob.bytes[pos / 8 + 1] == 0x38) {
        const auto parsed = parse_emdf(blob.bytes, pos, blob.bit_count - pos);
        if (parsed.error != EmdfError::none) {
            const auto status = parsed.error == EmdfError::unsupported_version ?
                                Status::unsupported_emdf_version : Status::corrupt_emdf;
            fail(status, Stage::metadata, blob.source_byte_offset, static_cast<int>(parsed.error),
                 blob.source_bit_offset + parsed.error_bit);
        }
        region.container_starts.push_back(pos);
        pos = parsed.next_bit;
    }
}

// TS 102 366 Table E.1.4. The coded sequence follows the transmitted locations,
// with left before right in each pair. The decoder returns native AVChannel order.
std::array<AVChannel, 6> coded_channels(std::uint16_t map) noexcept {
    constexpr std::array<std::uint64_t, 16> locations{
        AV_CH_FRONT_LEFT, AV_CH_FRONT_CENTER, AV_CH_FRONT_RIGHT, AV_CH_SIDE_LEFT, AV_CH_SIDE_RIGHT,
        AV_CH_FRONT_LEFT_OF_CENTER | AV_CH_FRONT_RIGHT_OF_CENTER, AV_CH_BACK_LEFT | AV_CH_BACK_RIGHT,
        AV_CH_BACK_CENTER, AV_CH_TOP_CENTER, AV_CH_SURROUND_DIRECT_LEFT | AV_CH_SURROUND_DIRECT_RIGHT,
        AV_CH_WIDE_LEFT | AV_CH_WIDE_RIGHT, AV_CH_TOP_FRONT_LEFT | AV_CH_TOP_FRONT_RIGHT,
        AV_CH_TOP_FRONT_CENTER, AV_CH_TOP_SURROUND_LEFT | AV_CH_TOP_SURROUND_RIGHT,
        AV_CH_LOW_FREQUENCY_2, AV_CH_LOW_FREQUENCY};
    std::array<AVChannel, 6> channels{};
    std::size_t count = 0;
    for (std::size_t i = 0; i < locations.size(); ++i) {
        if (!(map & (0x8000U >> i))) continue;
        for (auto mask = locations[i]; mask; mask &= mask - 1)
            channels[count++] = static_cast<AVChannel>(std::countr_zero(mask));
    }
    return channels;
}

struct SelectedFrame {
    std::size_t byte_offset{};
    bool swapped{};
    std::span<const std::uint8_t> bytes;
    std::vector<std::uint8_t> normalized;
    eac3::Header header;

    void read(const Eac3SyncframeResult& input, std::uint64_t origin) {
        byte_offset = input.byte_offset;
        swapped = input.frame.header.byte_order == Eac3ByteOrder::word_swapped;
        bytes = input.frame.bytes;
        if (swapped) {
            normalized.resize(bytes.size());
            for (std::size_t i = 0; i < bytes.size(); ++i) normalized[i] = bytes[i ^ 1U];
            bytes = normalized;
        }
        if (input.frame.header.stream_type == Eac3StreamType::converted_from_ac3)
            fail(Status::unsupported_substream, Stage::input, origin + byte_offset,
                 static_cast<int>(Eac3SubstreamIssue::converted_from_ac3));
        if (!eac3::parse_header(bytes, header))
            fail(Status::corrupt_audio, Stage::bitstream_header, origin + byte_offset,
                 header.parser_detail ? header.parser_detail : AVERROR_INVALIDDATA);
    }
};

constexpr std::size_t max_dependents = 1 << 3;

struct SelectedTimeGroup {
    std::size_t byte_offset{};
    std::array<SelectedFrame, 1 + max_dependents> frames;
    std::size_t frame_count{};

    std::span<const SelectedFrame> inputs() const noexcept {
        return std::span(frames).first(frame_count);
    }
};

// AC-3 has a discrete frame-size table. Keep fscod and select the smallest
// valid frmsizecod large enough for the expanded syntax.
std::size_t select_ac3_frame_size(std::span<const std::uint8_t> bytes, std::size_t required,
                                  std::uint8_t& rate, std::uint64_t origin) {
    std::array<std::uint8_t, 7> prefix;
    std::copy_n(bytes.begin(), prefix.size(), prefix.begin());
    for (;;) {
        prefix[4] = ++rate;
        const auto parsed = parse_eac3_syncframe_header(prefix);
        if (parsed.error != Eac3Error::none)
            fail(Status::unsupported_audio_tool, Stage::send, origin, AVERROR(ENOSYS));
        if (parsed.header.frame_bytes >= required) return parsed.header.frame_bytes;
    }
}

void write_audio_packet(std::span<std::uint8_t> packet, const SelectedFrame& input,
                        const eac3::Regions& region, std::size_t bsi, bool trim_skips) {
    const auto& h = input.header;
    const auto bytes = input.bytes;
    const auto size = packet.size();
    auto* out = packet.data();
    std::fill(packet.begin(), packet.end(), 0);
    std::size_t pos = 0;
    const auto put = [&](unsigned width, unsigned value) {
        while (width != 0) {
            --width;
            out[pos / 8] |= static_cast<std::uint8_t>(((value >> width) & 1U) << (7 - pos % 8));
            ++pos;
        }
    };
    if (h.stream_type == Eac3StreamType::dependent) {
        append_bits(out, pos, {bytes, 0, 45}); // through bsid
        for (int p = 0; p < (h.acmod ? 1 : 2); ++p) {
            put(5, h.dialnorm[p]);
            ++pos; // compre = 0
        }
        pos = bsi;
    } else {
        append_bits(out, pos, {bytes, 0, bsi});
    }

    // Explicitly encode defaults that the decoder would otherwise
    // inherit from a previous block. All coordinates are source bits.
    auto start = h.bsi_end;
    auto fields = std::span(region.fields).first(region.count);
    const auto copy_to = [&](std::size_t end) {
        while (trim_skips && !fields.empty() && fields.front().block_index >= 0 &&
               fields.front().bit_offset - 10 < end) {
            const auto& skip = fields.front();
            append_bits(out, pos, {bytes, start, skip.bit_offset - 10 - start});
            ++pos; // skiple
            start = skip.bit_offset + skip.bit_count;
            fields = fields.subspan(1);
        }
        append_bits(out, pos, {bytes, start, end - start});
    };
    for (const auto& edit : std::span(region.expansions).first(region.expansion_count)) {
        copy_to(edit.offset);
        if (edit.raw) {
            put(edit.width - static_cast<unsigned>(edit.raw->bit_count), edit.value);
            append_bits(out, pos, *edit.raw);
        } else put(edit.width, edit.value);
        start = edit.offset + edit.remove;
    }
    copy_to(region.audio_end);
    // Distinguish otherwise identical sources for deterministic dither.
    // Retain the original source identifier and CRC in unused space.
    if (pos <= (size - 6) * 8) {
        out[size - 6] = bytes[2];
        out[size - 5] = bytes[bytes.size() - 2];
        out[size - 4] = bytes.back();
    }
}

// TS 102 366 §7.7. A signed exponent precedes the fraction of a 1.f mantissa.
float range_gain(std::uint8_t word, unsigned fraction_bits) noexcept {
    const auto exponent = static_cast<std::int8_t>(word) >> fraction_bits;
    const auto scale = 1U << fraction_bits;
    return std::ldexp(1.f + static_cast<float>(word % scale) / scale, exponent);
}

using Gains = std::array<float, 7>; // Previous block, then up to six blocks in this frame.

Gains block_gains(const Eac3DecoderOptions& options, const eac3::Header& h, unsigned programme,
                  const eac3::Header& owner, const eac3::Regions& region, std::optional<float> previous) {
    const auto dialnorm = h.dialnorm[programme] ? h.dialnorm[programme] : 31;
    const float level = options.target_level ?
        std::exp2(static_cast<float>(options.target_level + dialnorm) / 6.f) : 1.f;
    const auto heavy = owner.compr[programme];
    const float scale = static_cast<float>(options.drc_scale);
    float gain = 1.f;
    Gains gains{};
    for (int i = 0; i < h.num_blocks; ++i) {
        if (options.heavy_compr && heavy) {
            gain = range_gain(*heavy, 4);
        } else if (const auto word = region.dynrng[i][programme]; word && scale != 0.f) {
            const float range = range_gain(*word, 5);
            gain = range < 1.f && scale > 1.f ? range : std::pow(range, scale);
        }
        gains[i + 1] = gain * level;
    }
    gains[0] = previous.value_or(gains[1]);
    return gains;
}

// TS 102 366 §7.9.4. The KBD window (alpha 5) pairs output samples n and
// 255-n in a rotation of the preceding and current inverse transforms.
// Undo that rotation to apply each block's own gain across their overlap.
void apply_gains(std::span<float> samples, const Gains& gains) {
    for (std::size_t block = 0; block * 256 < samples.size(); ++block) {
        auto segment = samples.subspan(block * 256, 256);
        const auto previous = gains[block], current = gains[block + 1];
        if (previous == current) {
            if (current != 1.f)
                for (auto& sample : segment) sample *= current;
            continue;
        }
        static const auto window = [] {
            std::array<double, 256> rise;
            double sum = 0;
            for (std::size_t i = 0; i < rise.size(); ++i) {
                const double x = static_cast<double>(i) / 128 - 1;
                sum += av_bessel_i0(5 * std::numbers::pi * std::sqrt(1 - x * x));
                rise[i] = sum;
            }
            for (auto& weight : rise) weight = std::sqrt(weight / (sum + 1));
            return rise;
        }();
        for (std::size_t n = 0; n < 128; ++n) {
            const auto m = 255 - n;
            const auto a = window[n], b = window[m];
            const auto tail = previous * (b * segment[n] + a * segment[m]);
            const auto head = current * (b * segment[m] - a * segment[n]);
            segment[n] = static_cast<float>(b * tail - a * head);
            segment[m] = static_cast<float>(a * tail + b * head);
        }
    }
}

} // namespace

EmdfContainer DecodedBaseFrame::container(std::size_t region, std::size_t index) const {
    const auto& blob = scene->data().blobs.at(region);
    const auto pos = regions.at(region).container_starts.at(index);
    return parse_emdf(blob.bytes, pos, blob.bit_count - pos).container;
}

struct FfmpegEac3Decoder::Impl {
    Eac3DecoderOptions options;
    std::uint64_t epoch{};
    std::int64_t next_sample{};
    bool failed{};
    struct Source {
        AVCodecContext* context{};
        AVFrame* frame{};
        std::array<std::optional<float>, 2> previous_gain;
    };
    std::array<Source, 1 + max_dependents> sources{};
    AVPacket* packet{};
    AVFrame* extra{};

    struct DependentChannels {
        int acmod;
        bool lfe;
        std::uint16_t map; // Effective coded identities, including implicit mappings.
        bool operator==(const DependentChannels&) const = default;
    };
    struct StreamConfig {
        Eac3StreamType primary_type;
        std::uint32_t sample_rate;
        std::uint8_t acmod;
        bool lfe;
        std::array<std::optional<DependentChannels>, max_dependents> dependents;
        bool operator==(const StreamConfig&) const = default;
    };
    std::optional<StreamConfig> format;

    ~Impl() { close(); }
    void close() noexcept {
        for (auto& source : sources) {
            avcodec_free_context(&source.context);
            av_frame_free(&source.frame);
            source.previous_gain = {};
        }
        av_packet_free(&packet);
        av_frame_free(&extra);
        format.reset();
    }

    void open(std::span<const SelectedFrame> inputs, std::uint64_t origin) {
        const auto first = origin + inputs.front().byte_offset;
        const auto* codec = avcodec_find_decoder_by_name("eac3");
        if (!codec) fail(Status::backend_error, Stage::configure, first, AVERROR_DECODER_NOT_FOUND);
        if (!(options.drc_scale >= 0 && options.drc_scale <= 6) ||
            options.target_level < -31 || options.target_level > 0)
            fail(Status::backend_error, Stage::configure, first, AVERROR(ERANGE));

        packet = av_packet_alloc();
        extra = av_frame_alloc();
        if (!packet || !extra) fail(Status::out_of_memory, Stage::configure, first, AVERROR(ENOMEM));
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto offset = origin + inputs[i].byte_offset;
            auto& source = sources[i];
            auto* context = source.context = avcodec_alloc_context3(codec);
            source.frame = av_frame_alloc();
            if (!context || !source.frame)
                fail(Status::out_of_memory, Stage::configure, offset, AVERROR(ENOMEM));
            context->thread_count = 1;
            context->err_recognition = AV_EF_CRCCHECK | AV_EF_EXPLODE;
            context->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
            check_ffmpeg(avcodec_open2(context, codec, nullptr), Stage::configure, offset);

            // FFmpeg 9.0.2 initially treats delay samples as downmixed on the
            // first mixed-window block. Flush before any audio, then set the
            // options cleared by flush. Programme gains are applied by OOA.
            avcodec_flush_buffers(context);
            const auto set = [&](const char* name, int value) {
                check_ffmpeg(av_opt_set_int(context, name, value, AV_OPT_SEARCH_CHILDREN), Stage::configure, offset);
            };
            set("drc_scale", 0);
            set("target_level", 0);
            set("heavy_compr", 0);
            set("cons_noisegen", options.cons_noisegen);
        }
    }

    void prepare_packet(const SelectedFrame& input, const eac3::Regions& region, std::uint64_t origin) {
        const auto& h = input.header;
        const auto bytes = input.bytes;
        const bool dependent = h.stream_type == Eac3StreamType::dependent;
        const auto edits = std::span(region.expansions).first(region.expansion_count);
        const bool repack = dependent || !edits.empty();

        // TS 102 366 E.1.2.2-4: strmtyp 2 and dependent frames share the
        // same audfrm/audblk syntax (no convexpstr or convsnroffste).
        // The decoder-only BSI retains dialnorm, with mixmdate, infomdate,
        // frmsizecod (or blkid) and addbsie all zero.
        const std::size_t bsi = dependent ?
            45 + (h.acmod ? 6 : 12) + 2 + (h.num_blocks == 6 ? 6 : 1) + 1 : h.bsi_end;
        std::size_t audio_bits = region.audio_end - h.bsi_end;
        for (const auto& edit : edits) audio_bits = audio_bits - edit.remove + edit.width;
        // Leave skip fields in the source scene. When an expansion needs
        // their space in the decoder packet, encode just skiple = 0.
        const auto fields = std::span(region.fields).first(region.count);
        const bool trim_skips = bsi + audio_bits + 18 > bytes.size() * 8;
        if (trim_skips)
            for (const auto& field : fields)
                if (field.block_index >= 0) audio_bits -= 9 + field.bit_count;
        auto size = std::max(bytes.size(), 2 * ((bsi + audio_bits + 18 + 15) / 16));
        auto ac3_rate = bytes[4];
        if (size > 4096)
            fail(Status::unsupported_audio_tool, Stage::send, origin, AVERROR(ENOSYS));
        if (!h.is_eac3 && size > bytes.size())
            size = select_ac3_frame_size(bytes, size, ac3_rate, origin);
        av_packet_unref(packet);
        check_ffmpeg(av_new_packet(packet, static_cast<int>(size)), Stage::configure, origin);
        auto* out = packet->data;

        // The public decoder accepts a standalone ID 0. Only this packet
        // changes. Identity, CRC validation and metadata use the source.
        if (!repack) {
            std::copy(bytes.begin(), bytes.end(), out);
            if (h.substream_id == 0) return;
        } else {
            write_audio_packet({out, size}, input, region, bsi, trim_skips);
        }
        std::size_t crc_begin = 2;
        if (h.is_eac3) {
            const auto frmsiz = size / 2 - 1;
            out[2] = static_cast<std::uint8_t>((dependent ? 0x80 : 0) | (frmsiz >> 8));
            out[3] = static_cast<std::uint8_t>(frmsiz);
        } else {
            out[4] = ac3_rate;
            crc_begin = 2 * (size / 4 + size / 16);
            write_ac3_crc1({out, crc_begin});
        }
        const auto crc = av_crc(av_crc_get_table(AV_CRC_16_ANSI), 0, out + crc_begin, size - crc_begin - 2);
        out[size - 2] = static_cast<std::uint8_t>(crc);
        out[size - 1] = static_cast<std::uint8_t>(crc >> 8);
    }

    void decode_source(Source& source, const SelectedFrame& input, const eac3::Regions& region,
                       std::uint64_t origin) {
        prepare_packet(input, region, origin);
        av_frame_unref(source.frame);
        check_ffmpeg(avcodec_send_packet(source.context, packet), Stage::send, origin);
        auto* frame = source.frame;
        const int received = avcodec_receive_frame(source.context, frame);
        if (received == AVERROR(EAGAIN)) fail(Status::unexpected_output, Stage::receive, origin);
        check_ffmpeg(received, Stage::receive, origin);
        if (frame->decode_error_flags)
            fail(Status::corrupt_audio, Stage::audio_frame, origin, frame->decode_error_flags);
        const auto& h = input.header;
        if (frame->nb_samples != 256 * h.num_blocks || frame->sample_rate != h.sample_rate ||
            frame->format != AV_SAMPLE_FMT_FLTP || frame->ch_layout.order != AV_CHANNEL_ORDER_NATIVE ||
            frame->ch_layout.nb_channels != eac3::fullband_channels(h.acmod) + h.lfeon)
            fail(Status::unexpected_output, Stage::audio_frame, origin);

        const int drained = avcodec_receive_frame(source.context, extra);
        if (drained != AVERROR(EAGAIN)) {
            check_ffmpeg(drained, Stage::receive, origin);
            fail(Status::unexpected_output, Stage::audio_frame, origin);
        }
    }

    StreamConfig inspect_config(std::span<const SelectedFrame> inputs, std::uint64_t origin) const {
        const auto& primary = inputs.front();
        const auto& h = primary.header;
        StreamConfig config{h.stream_type, static_cast<std::uint32_t>(h.sample_rate),
                            static_cast<std::uint8_t>(h.acmod), h.lfeon, {}};
        if (inputs.size() == 1) return config;

        const bool multiple = inputs.size() > 2;
        if (h.acmod == 0) {
            const auto issue = multiple ? Eac3SubstreamIssue::dual_mono_with_multiple_dependents :
                                          Eac3SubstreamIssue::dual_mono_with_dependent;
            const auto offset = multiple ? primary.byte_offset : inputs[1].byte_offset;
            fail(Status::unsupported_substream, Stage::input, origin + offset, static_cast<int>(issue));
        }

        std::uint16_t dependent_map = 0;
        const auto dependents = inputs.subspan(1);
        for (std::size_t id = 0; id < dependents.size(); ++id) {
            const auto& dependent = dependents[id];
            const auto dep_source = origin + dependent.byte_offset;
            const auto& parsed = dependent.header;
            if (parsed.acmod == 0 && (multiple || !parsed.channel_map_present)) {
                const auto issue = multiple ? Eac3SubstreamIssue::dual_mono_with_multiple_dependents :
                                              Eac3SubstreamIssue::dual_mono_dependent_without_channel_map;
                fail(Status::unsupported_substream, Stage::input, dep_source, static_cast<int>(issue));
            }
            if (multiple) {
                if (dependent_map & parsed.channel_map)
                    fail(Status::unsupported_substream, Stage::input, dep_source,
                         static_cast<int>(Eac3SubstreamIssue::conflicting_dependent_channels));
                dependent_map |= parsed.channel_map;
                if (eac3::mapped_channel_count(h.channel_map | dependent_map) > 16)
                    fail(Status::unsupported_substream, Stage::input, dep_source,
                         static_cast<int>(Eac3SubstreamIssue::channel_union_exceeds_limit));
            }
            config.dependents[id] = DependentChannels{parsed.acmod, parsed.lfeon, parsed.channel_map};
        }
        return config;
    }

    static void copy_regions(DecodedBaseFrame& decoded, SceneFrameData& data, const SelectedFrame& input,
                             const eac3::Regions& regions, std::uint64_t origin) {
        const auto& h = input.header;
        for (const auto& field : std::span(regions.fields).first(regions.count)) {
            const auto kind = field.block_index < 0 ? Eac3RegionKind::auxiliary : Eac3RegionKind::skip;
            NativeBlob blob;
            blob.format_namespace = h.is_eac3 ? "eac3." : "ac3.";
            blob.format_namespace += kind == Eac3RegionKind::skip ? "skipfld" : "auxdata";
            blob.access_unit = decoded.access_unit;
            blob.source_byte_offset = origin + input.byte_offset;
            blob.word_swapped = input.swapped;
            blob.source_bit_offset = field.bit_offset;
            blob.bit_count = field.bit_count;
            blob.bytes.resize((field.bit_count + 7) / 8);
            std::size_t position = 0;
            append_bits(blob.bytes.data(), position, {input.bytes, field.bit_offset, field.bit_count});
            Eac3DecodedRegion region{kind, h.stream_type, static_cast<unsigned>(h.substream_id), field.block_index, {}};
            identify_containers(blob, region);
            data.blobs.push_back(std::move(blob));
            decoded.regions.push_back(std::move(region));
        }
    }

    DecodedBaseFrame decode_group(std::span<const SelectedFrame> inputs, std::uint64_t au,
                                  std::uint64_t origin, std::int64_t start) {
        const auto source = origin + inputs.front().byte_offset;
        const auto& primary = inputs.front().header;
        const auto& owner = inputs.back().header;
        std::array<eac3::Regions, 1 + max_dependents> regions;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto& input = inputs[i];
            if (!eac3::valid_crc(input.bytes))
                fail(Status::corrupt_audio, Stage::send, source, AVERROR_INVALIDDATA);
            const auto status = eac3::parse_regions(input.bytes, input.header, regions[i]);
            if (status == eac3::ParseStatus::unsupported)
                fail(Status::unsupported_audio_tool, Stage::send, source, AVERROR_PATCHWELCOME);
            if (status != eac3::ParseStatus::ok)
                fail(Status::corrupt_audio, Stage::send, source, AVERROR_INVALIDDATA);
            if (inputs.size() > 2 && i > 0) {
                const bool last = i == inputs.size() - 1;
                if (input.header.compr[0].has_value() != last ||
                    (!last && std::any_of(regions[i].dynrng.begin(), regions[i].dynrng.end(),
                                          [](const auto& words) { return words[0].has_value(); })))
                    fail(Status::corrupt_audio, Stage::send, source, AVERROR_INVALIDDATA);
            }
        }

        DecodedBaseFrame decoded;
        decoded.access_unit = au;
        decoded.source_byte_offset = source;
        decoded.metadata_owner_byte_offset = origin + inputs.back().byte_offset;
        if (primary.acmod == 0) decoded.selected_dual_mono_programme = options.dual_mono_programme;
        struct Plane {
            const float* samples;
            Gains gains;
        };
        std::array<Plane, 64> planes{};
        std::uint64_t mask = 0;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            auto& slot = sources[i];
            const auto& h = inputs[i].header;
            decode_source(slot, inputs[i], regions[i], source);
            decoded.eac3_extension_type_a |= h.eac3_extension_type_a;
            const auto coded = coded_channels(eac3::default_channel_map(h.acmod, h.lfeon));
            const auto mapped = coded_channels(h.channel_map);
            std::array<Gains, 2> gains;
            for (unsigned p = 0; p < (h.acmod ? 1U : 2U); ++p) {
                gains[p] = block_gains(options, h, p, owner, regions[inputs.size() - 1], slot.previous_gain[p]);
                slot.previous_gain[p] = gains[p][h.num_blocks];
            }
            for (int ch = 0; ch < slot.frame->ch_layout.nb_channels; ++ch) {
                const auto index = av_channel_layout_index_from_channel(&slot.frame->ch_layout, coded[ch]);
                if (index < 0) fail(Status::unexpected_output, Stage::audio_frame, source);
                auto channel = mapped[ch];
                if (primary.acmod == 0 && channel != AV_CHAN_LOW_FREQUENCY) {
                    // TS 102 366 6.8.1 routes the selected Ch1 or Ch2 into centre.
                    const auto selected = options.dual_mono_programme == Eac3DualMonoProgramme::first ?
                                          AV_CHAN_FRONT_LEFT : AV_CHAN_FRONT_RIGHT;
                    if (channel != selected) continue;
                    channel = AV_CHAN_FRONT_CENTER;
                }
                const unsigned programme = h.acmod == 0 && ch == 1;
                // A dependent replaces an earlier plane at the same location.
                planes[channel] = {reinterpret_cast<const float*>(slot.frame->extended_data[index]), gains[programme]};
                mask |= std::uint64_t{1} << channel;
            }
        }

        SceneFrameData data;
        const auto* frame = sources.front().frame;
        data.info = {epoch, static_cast<std::uint32_t>(frame->sample_rate), start,
                     static_cast<std::uint32_t>(frame->nb_samples), {}};
        DirectSpeakers bed;
        bed.surround_reference = surround_reference(mask);
        for (; mask; mask &= mask - 1) {
            const auto channel = static_cast<AVChannel>(std::countr_zero(mask));
            const auto& plane = planes[channel];
            bed.layout.push_back({speaker_role(channel, source), {}, 0});
            const auto id = static_cast<SignalId>(static_cast<unsigned>(channel) + 1);
            bed.signals.push_back(id);
            data.planes.push_back({id, {plane.samples, plane.samples + frame->nb_samples}});
            apply_gains(data.planes.back().samples, plane.gains);
        }
        data.elements.push_back({ElementId{1}, std::move(bed)});
        for (std::size_t i = 0; i < inputs.size(); ++i)
            copy_regions(decoded, data, inputs[i], regions[i], origin);
        auto scene = SceneFrame::create(data);
        if (!scene) fail(Status::invalid_scene, Stage::scene, source, static_cast<int>(scene.error));
        decoded.scene = std::move(scene.frame);
        return decoded;
    }
};

FfmpegEac3Decoder::FfmpegEac3Decoder(Eac3DecoderOptions options, std::uint64_t epoch,
                                     std::int64_t start_sample) : impl_(std::make_unique<Impl>()) {
    impl_->options = options;
    impl_->epoch = epoch;
    impl_->next_sample = start_sample;
}
FfmpegEac3Decoder::~FfmpegEac3Decoder() = default;

void FfmpegEac3Decoder::reset(std::uint64_t epoch, std::int64_t start_sample) noexcept {
    impl_->close();
    impl_->epoch = epoch;
    impl_->next_sample = start_sample;
    impl_->failed = false;
}

void FfmpegEac3Decoder::set_epoch(std::uint64_t epoch) noexcept {
    impl_->epoch = epoch;
}

Eac3DecodeResult FfmpegEac3Decoder::decode(std::span<const std::uint8_t> au, std::uint64_t au_id,
                                           std::uint64_t origin) {
    if (impl_->failed) return {{Status::reset_required, Stage::input, 0, origin, {}}, 0, {}};
    if (au.size() > std::numeric_limits<std::uint64_t>::max() - origin ||
        impl_->next_sample > std::numeric_limits<std::int64_t>::max() - 1536)
        return {{Status::invalid_origin, Stage::input, 0, origin, {}}, 0, {}};

    try {
        const auto inspected = inspect_eac3_access_unit(au);
        if (inspected.error != Eac3Error::none)
            fail(Status::invalid_access_unit, Stage::input, origin + inspected.byte_offset,
                 static_cast<int>(inspected.error));

        const auto selected_id = impl_->options.independent_substream_id;
        if (selected_id >= inspected.info.independent_substreams)
            fail(Status::unsupported_substream, Stage::input, origin,
                 static_cast<int>(Eac3SubstreamIssue::presentation_not_found));

        // The AU validator guarantees at most six groups and the same sequential
        // programme IDs in each. At most eight dependents belong to the preceding independent.
        std::array<SelectedTimeGroup, 6> time_groups;
        std::size_t group_count = 0;
        bool selected_owner = false;
        Eac3SyncframeReader reader(au);
        while (reader.position() < au.size()) {
            const auto input = reader.next();
            const auto& header = input.frame.header;
            if (header.stream_type != Eac3StreamType::dependent) {
                if (header.substream_id == 0) time_groups[group_count++].byte_offset = input.byte_offset;
                selected_owner = header.substream_id == selected_id;
                if (selected_owner) {
                    auto& group = time_groups[group_count - 1];
                    group.frames[0].read(input, origin);
                    group.frame_count = 1;
                }
            } else if (selected_owner) {
                auto& group = time_groups[group_count - 1];
                group.frames[group.frame_count++].read(input, origin);
            }
        }
        const auto groups = std::span(time_groups).first(group_count);
        std::optional<Impl::StreamConfig> au_format;
        for (const auto& group : groups) {
            const auto inputs = group.inputs();
            const auto config = impl_->inspect_config(inputs, origin);
            if (au_format && *au_format != config)
                fail(Status::invalid_access_unit, Stage::input, origin + inputs.front().byte_offset,
                     static_cast<int>(Eac3Error::inconsistent_substream_configuration));
            au_format = config;
        }
        if (impl_->format && impl_->format != au_format)
            fail(Status::configuration_changed, Stage::input, origin);

        if (!impl_->format) impl_->open(groups.front().inputs(), origin);
        Eac3DecodeResult result{};
        auto start = impl_->next_sample;
        for (const auto& group : groups) {
            const auto inputs = group.inputs();
            auto decoded = impl_->decode_group(inputs, au_id, origin, start);
            decoded.time_group_byte_offset = origin + group.byte_offset;
            start += decoded.scene->data().info.sample_count;
            result.frames.push_back(std::move(decoded));
        }
        impl_->format = au_format;
        impl_->next_sample = start;
        result.accepted_bytes = au.size();
        return result;
    } catch (const Eac3DecodeDiagnostic& diagnostic) {
        impl_->close();
        impl_->failed = true;
        return {diagnostic, 0, {}};
    } catch (const std::bad_alloc&) {
        impl_->close();
        impl_->failed = true;
        return {{Status::out_of_memory, Stage::input, AVERROR(ENOMEM), origin, {}}, 0, {}};
    }
}

} // namespace ooa
