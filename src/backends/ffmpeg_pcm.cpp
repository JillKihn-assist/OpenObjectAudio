// SPDX-License-Identifier: Apache-2.0
#include "ffmpeg_pcm.hpp"
#include "../audio_math.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
}

namespace ooa::eac3 {
namespace {
void check_ffmpeg(int result, Stage stage, std::uint64_t source) {
    if (result >= 0) return;
    Status status = Status::backend_error;
    if (result == AVERROR(ENOMEM)) status = Status::out_of_memory;
    if (result == AVERROR_INVALIDDATA) status = Status::corrupt_audio;
    if (result == AVERROR(ENOSYS) || result == AVERROR_PATCHWELCOME) status = Status::unsupported_audio_tool;
    fail(status, stage, source, result);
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
                        const Regions& region, std::size_t bsi, bool trim_skips) {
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

} // namespace

FfmpegPcm::~FfmpegPcm() {
    avcodec_free_context(&context);
    av_frame_free(&frame);
    av_packet_free(&packet);
    av_frame_free(&extra);
}

void FfmpegPcm::open(bool consistent_noise, std::uint64_t offset) {
    const auto* codec = avcodec_find_decoder_by_name("eac3");
    if (!codec) fail(Status::backend_error, Stage::configure, offset, AVERROR_DECODER_NOT_FOUND);
    packet = av_packet_alloc();
    extra = av_frame_alloc();
    if (!packet || !extra) fail(Status::out_of_memory, Stage::configure, offset, AVERROR(ENOMEM));
    context = avcodec_alloc_context3(codec);
    frame = av_frame_alloc();
    if (!context || !frame)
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
    set("cons_noisegen", consistent_noise);
}

void FfmpegPcm::prepare_packet(const SelectedFrame& input, const Regions& region, std::uint64_t origin) {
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
    const auto crc = crc16_ansi({out + crc_begin, size - crc_begin - 2});
    out[size - 2] = static_cast<std::uint8_t>(crc);
    out[size - 1] = static_cast<std::uint8_t>(crc >> 8);
}

ParseStatus FfmpegPcm::read(const SelectedFrame& input, Regions& regions, std::uint64_t origin) {
    const auto status = parse_regions(input.bytes, input.header, regions);
    if (status != ParseStatus::ok) return status;
    prepare_packet(input, regions, origin);
    av_frame_unref(frame);
    check_ffmpeg(avcodec_send_packet(context, packet), Stage::send, origin);
    const int received = avcodec_receive_frame(context, frame);
    if (received == AVERROR(EAGAIN)) fail(Status::unexpected_output, Stage::receive, origin);
    check_ffmpeg(received, Stage::receive, origin);
    if (frame->decode_error_flags)
        fail(Status::corrupt_audio, Stage::audio_frame, origin, frame->decode_error_flags);
    const auto& h = input.header;
    if (frame->nb_samples != 256 * h.num_blocks || frame->sample_rate != h.sample_rate ||
        frame->format != AV_SAMPLE_FMT_FLTP || frame->ch_layout.order != AV_CHANNEL_ORDER_NATIVE ||
        frame->ch_layout.nb_channels != fullband_channels(h.acmod) + h.lfeon)
        fail(Status::unexpected_output, Stage::audio_frame, origin);

    const int drained = avcodec_receive_frame(context, extra);
    if (drained != AVERROR(EAGAIN)) {
        check_ffmpeg(drained, Stage::receive, origin);
        fail(Status::unexpected_output, Stage::audio_frame, origin);
    }
    check_ffmpeg(av_frame_make_writable(frame), Stage::audio_frame, origin);
    const auto coded = coded_channels(default_channel_map(h.acmod, h.lfeon));
    for (int ch = 0; ch < frame->ch_layout.nb_channels; ++ch) {
        const auto channel = static_cast<AVChannel>(coded[ch].id - 1);
        const auto index = av_channel_layout_index_from_channel(&frame->ch_layout, channel);
        if (index < 0) fail(Status::unexpected_output, Stage::audio_frame, origin);
        planes[ch] = reinterpret_cast<float*>(frame->extended_data[index]);
    }
    return ParseStatus::ok;
}

} // namespace ooa::eac3
