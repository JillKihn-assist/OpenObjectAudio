// SPDX-License-Identifier: Apache-2.0
#include "ffmpeg_eac3_decoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/ooa_eac3.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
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

struct Candidate {
    int packet_offset, block, bit_offset, bit_count;
    Eac3RegionKind kind;
    std::vector<std::uint8_t> syncframe;
};

struct Observations {
    std::vector<Candidate> list;
    int error{};
};

int observe(void* opaque, const OOAEC3RegionV1* region) noexcept {
    auto& events = *static_cast<Observations*>(opaque);
    try {
        events.list.push_back({region->packet_byte_offset, region->block_index,
                               region->bit_offset, region->bit_count,
                               region->kind == OOA_EAC3_SKIP ? Eac3RegionKind::skip : Eac3RegionKind::auxiliary,
                               {region->syncframe, region->syncframe + region->syncframe_size}});
        return 0;
    } catch (const std::bad_alloc&) {
        events.error = AVERROR(ENOMEM);
    } catch (...) {
        events.error = AVERROR_EXTERNAL;
    }
    return 1;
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

std::vector<std::uint8_t> pack_bits(BitRange range) {
    auto bits = BitReader::from_range(range).value();
    std::vector<std::uint8_t> bytes;
    bytes.reserve((range.bit_count + 7) / 8);
    while (bits.remaining_bits()) {
        const auto width = static_cast<unsigned>(std::min<std::size_t>(8, bits.remaining_bits()));
        std::uint64_t value{};
        (void)bits.read(width, value);
        bytes.push_back(static_cast<std::uint8_t>(value << (8 - width)));
    }
    return bytes;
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

void copy_syncframe(const Eac3SyncframeView& frame, std::uint8_t* out) {
    if (frame.header.byte_order == Eac3ByteOrder::big_endian)
        std::copy(frame.bytes.begin(), frame.bytes.end(), out);
    else
        for (std::size_t i = 0; i < frame.bytes.size(); ++i)
            out[i] = frame.bytes[i ^ 1U];
}

OOAEC3HeaderV1 channel_header(const Eac3SyncframeResult& input, std::uint64_t origin) {
    const auto source = origin + input.byte_offset;
    // frmsiz encodes an 11-bit word count minus one.
    std::array<std::uint8_t, 2 * (1 << 11)> normalized;
    auto bytes = input.frame.bytes;
    if (input.frame.header.byte_order == Eac3ByteOrder::word_swapped) {
        copy_syncframe(input.frame, normalized.data());
        bytes = std::span(normalized).first(bytes.size());
    }
    OOAEC3HeaderV1 parsed{};
    const int status = ooa_eac3_parse_header_v1(bytes.data(), input.frame.header.frame_bytes, &parsed);
    if (parsed.parser_detail && status == AVERROR_INVALIDDATA)
        fail(Status::corrupt_audio, Stage::bitstream_header, source, parsed.parser_detail);
    check_ffmpeg(status, Stage::bitstream_header, source);
    return parsed;
}

int mapped_channel_count(std::uint16_t map) noexcept {
    // TS 102 366 table E.1.4 assigns two locations to each of these map bits.
    constexpr std::uint16_t pairs = 0x0400 | 0x0200 | 0x0040 | 0x0020 | 0x0010 | 0x0004;
    return std::popcount(map) + std::popcount(static_cast<std::uint16_t>(map & pairs));
}

constexpr std::size_t max_dependents = 1 << 3;

struct SelectedTimeGroup {
    std::size_t byte_offset{};
    std::array<Eac3SyncframeResult, 1 + max_dependents> frames;
    std::size_t frame_count{};

    std::span<const Eac3SyncframeResult> inputs() const noexcept {
        return std::span(frames).first(frame_count);
    }
};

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
    AVCodecContext* context{};
    AVPacket* packet{};
    AVFrame* frame{};
    Observations events;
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
        avcodec_free_context(&context);
        av_packet_free(&packet);
        av_frame_free(&frame);
        events = {};
        format.reset();
    }

    void open(std::uint64_t source) {
        const auto* codec = avcodec_find_decoder_by_name("eac3");
        if (!codec) fail(Status::backend_error, Stage::configure, source, AVERROR_DECODER_NOT_FOUND);
        context = avcodec_alloc_context3(codec);
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!context || !packet || !frame) fail(Status::out_of_memory, Stage::configure, source, AVERROR(ENOMEM));
        context->thread_count = 1;
        context->err_recognition = AV_EF_CRCCHECK | AV_EF_EXPLODE;
        context->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
        const auto check_option = [&](int code) { check_ffmpeg(code, Stage::configure, source); };
        check_option(av_opt_set_double(context->priv_data, "drc_scale", options.drc_scale, 0));
        check_option(av_opt_set_int(context->priv_data, "heavy_compr", options.heavy_compr, 0));
        check_option(av_opt_set_int(context->priv_data, "target_level", options.target_level, 0));
        check_option(av_opt_set_int(context->priv_data, "cons_noisegen", options.cons_noisegen, 0));
        check_option(avcodec_open2(context, codec, nullptr));
        check_ffmpeg(ooa_eac3_set_observer_v1(context, observe, &events), Stage::observer, source);
    }

    DecodedBaseFrame copy_frame(std::span<const Eac3SyncframeResult> inputs, std::uint64_t au,
                                std::uint64_t origin, std::int64_t start) const {
        const auto& first = inputs.front();
        const auto source = origin + first.byte_offset;
        DecodedBaseFrame decoded;
        decoded.access_unit = au;
        decoded.eac3_extension_type_a = context->profile == AV_PROFILE_EAC3_DDP_ATMOS;
        decoded.source_byte_offset = source;
        decoded.metadata_owner_byte_offset = origin + inputs.back().byte_offset;
        SceneFrameData data;
        data.info = {epoch, static_cast<std::uint32_t>(frame->sample_rate), start,
                     static_cast<std::uint32_t>(frame->nb_samples), {}};
        const bool dual_mono = first.frame.header.audio_coding_mode == 0;
        if (dual_mono) decoded.selected_dual_mono_programme = options.dual_mono_programme;
        DirectSpeakers bed;
        bed.surround_reference = surround_reference(frame->ch_layout.u.mask);
        for (int i = 0; i < frame->ch_layout.nb_channels; ++i) {
            auto channel = av_channel_layout_channel_from_index(&frame->ch_layout, i);
            if (dual_mono && channel != AV_CHAN_LOW_FREQUENCY) {
                // TS 102 366 6.8.1 routes the selected Ch1 or Ch2 into centre.
                const auto selected = options.dual_mono_programme == Eac3DualMonoProgramme::first ?
                                      AV_CHAN_FRONT_LEFT : AV_CHAN_FRONT_RIGHT;
                if (channel != selected) continue;
                channel = AV_CHAN_FRONT_CENTER;
            }
            bed.layout.push_back({speaker_role(channel, source), {}, 0});
            const auto id = static_cast<SignalId>(static_cast<unsigned>(channel) + 1);
            bed.signals.push_back(id);
            const auto* plane = reinterpret_cast<const float*>(frame->extended_data[i]);
            data.planes.push_back({id, {plane, plane + frame->nb_samples}});
        }
        data.elements.push_back({ElementId{1}, std::move(bed)});
        for (const auto& event : events.list) {
            const auto match = std::find_if(inputs.begin(), inputs.end(), [&](const Eac3SyncframeResult& input) {
                return input.byte_offset - first.byte_offset == static_cast<std::size_t>(event.packet_offset);
            });
            if (match == inputs.end()) fail(Status::unexpected_output, Stage::observer, source, event.packet_offset);
            const auto& input = *match;
            const auto& header = input.frame.header;
            NativeBlob blob;
            blob.format_namespace = header.stream_type == Eac3StreamType::ac3_core ? "ac3." : "eac3.";
            blob.format_namespace += event.kind == Eac3RegionKind::skip ? "skipfld" : "auxdata";
            blob.access_unit = au;
            blob.source_byte_offset = origin + input.byte_offset;
            blob.word_swapped = header.byte_order == Eac3ByteOrder::word_swapped;
            blob.source_bit_offset = event.bit_offset;
            blob.bit_count = event.bit_count;
            blob.bytes = pack_bits({event.syncframe, static_cast<std::size_t>(event.bit_offset),
                                    static_cast<std::size_t>(event.bit_count)});
            Eac3DecodedRegion region{event.kind, header.stream_type, header.substream_id, event.block, {}};
            identify_containers(blob, region);
            data.blobs.push_back(std::move(blob));
            decoded.regions.push_back(std::move(region));
        }
        auto scene = SceneFrame::create(data);
        if (!scene) fail(Status::invalid_scene, Stage::scene, source, static_cast<int>(scene.error));
        decoded.scene = std::move(scene.frame);
        return decoded;
    }

    void prepare_packet(std::span<const Eac3SyncframeResult> inputs, std::uint64_t origin) {
        const auto& first = inputs.front();
        const auto source = origin + first.byte_offset;
        const auto size = inputs.back().byte_offset - first.byte_offset + inputs.back().frame.bytes.size();
        av_packet_unref(packet);
        check_ffmpeg(av_new_packet(packet, static_cast<int>(size)), Stage::configure, source);
        for (const auto& input : inputs)
            copy_syncframe(input.frame, packet->data + (input.byte_offset - first.byte_offset));
    }

    StreamConfig inspect_config(std::span<const Eac3SyncframeResult> inputs, std::uint64_t origin) const {
        const auto& primary = inputs.front();
        const auto& h = primary.frame.header;
        if (h.stream_type == Eac3StreamType::converted_from_ac3)
            fail(Status::unsupported_substream, Stage::input, origin + primary.byte_offset,
                 static_cast<int>(Eac3SubstreamIssue::converted_from_ac3));
        StreamConfig config{h.stream_type, h.sample_rate_hz, h.audio_coding_mode, h.lfe_on, {}};
        if (inputs.size() == 1) return config;

        const bool multiple = inputs.size() > 2;
        if (h.audio_coding_mode == 0) {
            const auto issue = multiple ? Eac3SubstreamIssue::dual_mono_with_multiple_dependents :
                                          Eac3SubstreamIssue::dual_mono_with_dependent;
            const auto offset = multiple ? primary.byte_offset : inputs[1].byte_offset;
            fail(Status::unsupported_substream, Stage::input, origin + offset, static_cast<int>(issue));
        }

        const std::uint16_t primary_map = multiple ? channel_header(primary, origin).channel_map : 0;
        std::uint16_t dependent_map = 0;
        const auto dependents = inputs.subspan(1);
        for (std::size_t id = 0; id < dependents.size(); ++id) {
            const auto& dependent = dependents[id];
            const auto dep_source = origin + dependent.byte_offset;
            const auto parsed = channel_header(dependent, origin);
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
                if (mapped_channel_count(primary_map | dependent_map) > 16)
                    fail(Status::unsupported_substream, Stage::input, dep_source,
                         static_cast<int>(Eac3SubstreamIssue::channel_union_exceeds_limit));
            }
            config.dependents[id] = DependentChannels{parsed.acmod, parsed.lfe_on != 0, parsed.channel_map};
        }
        return config;
    }

    DecodedBaseFrame decode_group(std::span<const Eac3SyncframeResult> inputs, std::uint64_t au,
                                  std::uint64_t origin, std::int64_t start) {
        const auto& first = inputs.front();
        const auto source = origin + first.byte_offset;
        const auto& h = first.frame.header;
        int code = avcodec_send_packet(context, packet);
        check_ffmpeg(events.error, Stage::observer, source);
        check_ffmpeg(code, Stage::send, source);

        DecodedBaseFrame decoded;
        for (;;) {
            code = avcodec_receive_frame(context, frame);
            check_ffmpeg(events.error, Stage::observer, source);
            if (code == AVERROR(EAGAIN)) break;
            check_ffmpeg(code, Stage::receive, source);
            if (frame->decode_error_flags)
                fail(Status::corrupt_audio, Stage::audio_frame, source, frame->decode_error_flags);
            if (decoded.scene || frame->nb_samples != h.sample_count() ||
                frame->sample_rate != static_cast<int>(h.sample_rate_hz) || frame->format != AV_SAMPLE_FMT_FLTP ||
                frame->ch_layout.order != AV_CHANNEL_ORDER_NATIVE)
                fail(Status::unexpected_output, Stage::audio_frame, source);
            decoded = copy_frame(inputs, au, origin, start);
        }
        if (!decoded.scene) fail(Status::unexpected_output, Stage::receive, source);
        events.list.clear();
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
                    group.frames[0] = input;
                    group.frame_count = 1;
                }
            } else if (selected_owner) {
                auto& group = time_groups[group_count - 1];
                group.frames[group.frame_count++] = input;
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

        if (!impl_->context) impl_->open(origin + groups.front().inputs().front().byte_offset);
        Eac3DecodeResult result{};
        auto start = impl_->next_sample;
        for (const auto& group : groups) {
            const auto inputs = group.inputs();
            impl_->prepare_packet(inputs, origin);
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
