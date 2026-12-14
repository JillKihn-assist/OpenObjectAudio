// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_decoder.hpp>
#include <ooa/dts_access_unit.hpp>
#include "height.hpp"
#include "hd_objects.hpp"
#include "spatial_codes.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

namespace ooa {
namespace {

using Profile = DtsPcmProfile;
using Failure = DtsDecodeFailure;

Profile profile_of(int profile) noexcept {
    switch (profile) {
    case AV_PROFILE_DTS: return Profile::core;
    case AV_PROFILE_DTS_ES: return Profile::es;
    case AV_PROFILE_DTS_96_24: return Profile::core_96_24;
    case AV_PROFILE_DTS_HD_HRA: return Profile::hd_hra;
    case AV_PROFILE_DTS_HD_MA: return Profile::hd_ma;
    case AV_PROFILE_DTS_HD_MA_X: return Profile::hd_ma_x;
    case AV_PROFILE_DTS_HD_MA_X_IMAX: return Profile::hd_ma_x_imax;
    case AV_PROFILE_DTS_EXPRESS: return Profile::express;
    default: return Profile::unknown;
    }
}

struct HdLayout {
    unsigned clock{}, duration{}, channels{}, groups{}, rate{}, bits{};
};

// DTS-HD static fields can be omitted on subsequent packets of the same stream.
std::string_view configure(const DtsAccessUnitResult& unit, HdLayout& hd) noexcept {
    if (unit.core.termination) return "unsupported DTS termination frame";
    if (unit.core.encoder_version > 7) return "unsupported DTS encoder revision";
    if (unit.core.audio_mode == 1) return "DTS dual mono needs programme selection";
    if (!unit.has_hd()) {
        hd = {};
        return {};
    }
    const auto& frame = unit.hd;
    if (frame.asset_count != 1 || frame.presentation_count != 1)
        return "expected one DTS-HD presentation and one asset in ExSS 0";
    const auto& asset = frame.assets[0];
    if (asset.index != 0 || (frame.static_fields && frame.presentations[0].asset_masks[0] != 1))
        return "expected active DTS-HD asset 0";
    if (frame.static_fields) {
        if (!asset.one_to_one) return "DTS-HD asset does not declare speaker feeds";
        hd = {frame.reference_clock, frame.duration_samples, asset.channels, asset.channel_mask,
              asset.sample_rate, asset.pcm_bits};
    } else if (!hd.clock) {
        return "missing initial DTS-HD static fields";
    }
    // TS 102 114 table 7-15. dca consumes an external Core, never an
    // independent Core embedded in ExSS or auxiliary data as PCM.
    if ((asset.component_mask & 0x010) || asset.coding_mode == 3)
        return "unsupported DTS-HD embedded Core or auxiliary asset";
    if ((asset.component_mask & 0x001) && !unit.has_core())
        return "DTS-HD asset requires a Core substream";
    return {};
}

bool fell_back(Profile profile, const DtsFrame& core, unsigned components) noexcept {
    if (components & 0x200)
        return profile != Profile::hd_ma && profile != Profile::hd_ma_x && profile != Profile::hd_ma_x_imax;
    if (components & 0x100) return profile != Profile::express;
    if (components & 0x0e0) return profile != Profile::hd_hra;
    return core.extension_present && profile == Profile::core;
}

struct Channel {
    AVChannel id;
    SpeakerRole role;
    unsigned group; // TS 102 114 table 7-10.
    int height{-1}; // Extension plane folded into this speaker, for fixed 7.1.4.
};

// Output order is independent of libavcodec's native order (backs before sides).
constexpr Channel order[] = {
    {AV_CHAN_FRONT_LEFT, SpeakerRole::front_left, 0x002, 0},
    {AV_CHAN_FRONT_RIGHT, SpeakerRole::front_right, 0x002, 1},
    {AV_CHAN_FRONT_CENTER, SpeakerRole::centre, 0x001},
    {AV_CHAN_LOW_FREQUENCY, SpeakerRole::lfe, 0x008},
    {AV_CHAN_SIDE_LEFT, SpeakerRole::side_left, 0x800},
    {AV_CHAN_SIDE_RIGHT, SpeakerRole::side_right, 0x800},
    {AV_CHAN_BACK_LEFT, SpeakerRole::rear_left, 0x040, 2},
    {AV_CHAN_BACK_RIGHT, SpeakerRole::rear_right, 0x040, 3},
    {AV_CHAN_BACK_CENTER, SpeakerRole::back_centre, 0x010},
    {AV_CHAN_FRONT_LEFT_OF_CENTER, SpeakerRole::front_left_of_centre, 0x200},
    {AV_CHAN_FRONT_RIGHT_OF_CENTER, SpeakerRole::front_right_of_centre, 0x200},
    {AV_CHAN_TOP_FRONT_LEFT, SpeakerRole::top_front_left, 0x020},
    {AV_CHAN_TOP_FRONT_RIGHT, SpeakerRole::top_front_right, 0x020},
    {AV_CHAN_TOP_FRONT_CENTER, SpeakerRole::top_front_centre, 0x080},
    {AV_CHAN_TOP_CENTER, SpeakerRole::top_centre, 0x100},
    {AV_CHAN_TOP_BACK_LEFT, SpeakerRole::top_rear_left, 0x8000},
    {AV_CHAN_TOP_BACK_RIGHT, SpeakerRole::top_rear_right, 0x8000},
};

template <class T>
void interleave(const std::uint8_t* data, float scale, DtsPcmResult& output, std::size_t channel) {
    const auto* samples = reinterpret_cast<const T*>(data);
    for (std::size_t i = 0; i < output.frames; ++i)
        output.pcm[i * output.channels + channel] = static_cast<float>(samples[i]) * scale;
}

// Decode the point fold in reference order, independent of the native
// DCA channel ordering. Each Mode 0 point interpolates its preceding target
// gains. Coded rows and the height map use per-waveform Q15 rounding.
using PositionGains = std::array<std::optional<std::array<double, 8>>, dts::HdObjects::max_points>;

bool separate_channel(const std::uint8_t* data, const dts::HeightResult& fixed,
                      const dts::HdObjects* mode, const PositionGains& previous,
                      DtsPcmResult& output, std::size_t dest, int top) {
    const auto* bed = reinterpret_cast<const std::int32_t*>(data);
    const auto& overhead = mode ? mode->heights.pcm : fixed.pcm;
    const auto height_gain = top < 0 ? 0 : mode ? dts::gain_q15(mode->height_codes[top] - 1) : 23170;
    constexpr unsigned five_one[]{1, 2, 0, 5, 3, 4};
    constexpr unsigned seven_one[]{1, 2, 0, 3, 6, 7, 4, 5};
    const auto column = output.standard_heights ? seven_one[dest] : five_one[dest];
    std::array<double, dts::HdObjects::max_points> begin{}, step{};
    if (mode) {
        for (unsigned j = 0; j < mode->count; ++j) {
            const auto gain = mode->points[j].gains[column];
            begin[j] = mode->positional(j) && previous[j] ? (*previous[j])[column] : gain;
            step[j] = (gain - begin[j]) / output.frames;
        }
    }
    const auto contribution = [](std::int32_t sample, int gain) {
        return (std::int64_t{sample} * gain + 16384) >> 15;
    };
    for (std::size_t i = 0; i < output.frames; ++i) {
        const auto base = i * output.channels;
        double separated = bed[i] >> 8;
        if (mode) {
            for (unsigned j = 0; j < mode->count; ++j) {
                const auto value = mode->objects.pcm[j][i] * (begin[j] + i * step[j]);
                separated -= mode->positional(j) ? value : std::floor(value + 0.5);
            }
        }
        if (top >= 0) {
            const auto sample = overhead[top][i];
            separated -= contribution(sample, height_gain);
            output.pcm[base + 8 + top] = static_cast<float>(sample) * 0x1p-23f;
        }
        if (separated < -8388608 || separated > 8388607) return false;
        output.pcm[base + dest] = static_cast<float>(separated) * 0x1p-23f;
    }
    return true;
}

DtsPcmResult copy_frame(const AVFrame& frame, Profile profile, const DtsAccessUnitResult& unit,
                        HdLayout hd, const dts::HeightResult& heights, const dts::HdObjects* mode,
                        const PositionGains& previous) {
    if (frame.decode_error_flags || (frame.flags & AV_FRAME_FLAG_CORRUPT))
        return {.error = "corrupt DTS output", .failure = Failure::corrupt};
    if (profile == Profile::unknown || frame.ch_layout.order != AV_CHANNEL_ORDER_NATIVE)
        return {.error = "unsupported DTS decoder output", .failure = Failure::unsupported};
    DtsPcmResult output;
    output.profile = profile;
    output.compatibility_fallback = fell_back(profile, unit.core, unit.hd.assets[0].component_mask);
    output.standard_heights = heights.present || (mode && mode->has_heights());
    output.frames = static_cast<unsigned>(frame.nb_samples);
    output.sample_rate = static_cast<unsigned>(frame.sample_rate);
    output.channels = static_cast<unsigned>(frame.ch_layout.nb_channels);
    const auto matches_duration = [&](unsigned frames, unsigned rate) {
        return std::uint64_t{output.frames} * rate == std::uint64_t{output.sample_rate} * frames;
    };
    if ((unit.has_core() && !matches_duration(unit.core.samples, unit.core.sample_rate)) ||
        (hd.clock && !matches_duration(hd.duration, hd.clock)))
        return {.error = "DTS access unit duration mismatch", .failure = Failure::corrupt};
    if (output.compatibility_fallback) hd = {}; // The extension's speaker map no longer applies.
    if (hd.channels && output.channels != hd.channels)
        return {.error = "DTS-HD decoded channel count mismatch", .failure = Failure::corrupt};
    if (heights.present || mode) {
        const auto layout = output.standard_heights ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1;
        if (output.compatibility_fallback || (!mode && profile != Profile::hd_ma_x) ||
            frame.ch_layout.u.mask != layout || frame.sample_rate != 48000 ||
            frame.format != AV_SAMPLE_FMT_S32P)
            return {.error = "DTS:X extension requires its matching 48 kHz lossless bed",
                    .failure = Failure::unsupported_heights};
        if (output.standard_heights) output.channels += 4;
    }

    // dca exports both Ls/Rs and Lss/Rss as AV_CHAN_SIDE_*. Use the
    // declared assignment when available, otherwise the native bed layout.
    const bool sides = hd.groups ? (hd.groups & 0x800) != 0
                                 : (frame.ch_layout.u.mask & AV_CH_BACK_LEFT) != 0;
    unsigned groups = 0;
    output.pcm.resize(static_cast<std::size_t>(output.frames) * output.channels);
    for (auto channel : order) {
        const auto index = av_channel_layout_index_from_channel(&frame.ch_layout, channel.id);
        if (index < 0) continue;
        if (!sides && channel.group == 0x800) {
            channel.group = 0x004;
            channel.role = channel.id == AV_CHAN_SIDE_LEFT ? SpeakerRole::surround_left
                                                           : SpeakerRole::surround_right;
        }
        groups |= channel.group;
        const auto* data = frame.extended_data[index];
        const auto dest = output.speakers.size();
        if (mode || (heights.present && channel.height >= 0)) {
            const auto top = output.standard_heights ? channel.height : -1;
            if (!separate_channel(data, heights, mode, previous, output, dest, top))
                return {.error = "DTS:X unfolded bed exceeds signed 24-bit PCM", .failure = Failure::heights};
        } else {
            switch (frame.format) {
            case AV_SAMPLE_FMT_FLTP: interleave<float>(data, 1.f, output, dest); break;
            case AV_SAMPLE_FMT_S16P: interleave<std::int16_t>(data, 0x1p-15f, output, dest); break;
            case AV_SAMPLE_FMT_S32P: interleave<std::int32_t>(data, 0x1p-31f, output, dest); break;
            default: return {.error = "unsupported DTS PCM format", .failure = Failure::unsupported};
            }
        }
        output.speakers.push_back(channel.role);
    }
    if (mode) {
        output.hd_fold = mode->fold;
        output.hd_declarations = mode->declarations;
        output.hd_position_mask = mode->position_mask;
        output.hd_static_fields = unit.hd.static_fields;
        output.hd_core_residual = unit.hd.assets[0].xll.has_core_residual;
        output.objects.reserve(mode->count);
        for (unsigned j = 0; j < mode->count; ++j) {
            const auto& point = mode->points[j];
            auto& object = output.objects.emplace_back();
            object.index = j;
            object.azimuth_degrees = dts::azimuth_degrees(point.azimuth);
            object.elevation_degrees = dts::elevation_degrees(point.elevation);
            object.pcm.reserve(output.frames);
            for (auto sample : mode->objects.pcm[j])
                object.pcm.push_back(static_cast<float>(sample) * 0x1p-23f);
        }
    }
    if (output.standard_heights)
        output.speakers.insert(output.speakers.end(), {SpeakerRole::top_front_left,
            SpeakerRole::top_front_right, SpeakerRole::top_rear_left, SpeakerRole::top_rear_right});
    if (output.speakers.size() != output.channels || (hd.groups && groups != hd.groups))
        return {.error = "unsupported or inconsistent DTS speaker assignment", .failure = Failure::unsupported};
    if (frame.format == AV_SAMPLE_FMT_FLTP &&
        !std::all_of(output.pcm.begin(), output.pcm.end(), [](float x) { return std::isfinite(x); }))
        return {.error = "non-finite DTS sample", .failure = Failure::corrupt};
    return output;
}

} // namespace

struct DtsDecoder::State {
    AVCodecContext* context{};
    AVPacket* packet{};
    AVFrame* frame{};
    HdLayout hd{};
    unsigned reference_channels{};
    bool independent_modes{};
    PositionGains previous_position{};
    unsigned stream_id{};
    bool failed{};

    ~State() {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&context);
    }

    // The backend may retain a profile across packets. Require the matching
    // extension and a stable presentation on every AU.
    std::string_view check_extension(const DtsAccessUnitResult& unit, unsigned channels) {
        const auto& asset = unit.hd.assets[0];
        if (context && (reference_channels != channels || (channels && stream_id != asset.xll_stream_id)))
            return "DTS:X presentation changed, reset or select compatibility_bed";
        if (!channels) return {};
        // One complete XLL frame per AU keeps the verified tail and the decoded
        // frame on the same clock. Buffered cross-AU XLL is a separate case.
        if (unit.core.sample_rate != 48000 || asset.component_mask != 0x201 ||
            asset.components[0].byte_count != asset.xll.byte_count || asset.xll_delay_frames ||
            hd.rate != 48000 || hd.bits != 24 || hd.channels != channels ||
            hd.groups != (channels == 6 ? 0x00fu : 0x84bu) || hd.clock != 48000 || hd.duration != 512)
            return "unsupported DTS:X bed or timing, select compatibility_bed";
        // DCA maps both Ls/Rs and Lss/Rss to AV_CHAN_SIDE_*. Verify
        // the coded speaker identities before subtracting any waveform.
        if (asset.xll.direct_speaker_mask != (channels == 6 ? 0x03fu : 0x7a7u))
            return "DTS:X reference bed disagrees with XLL speaker assignments";
        reference_channels = channels;
        stream_id = asset.xll_stream_id;
        return {};
    }

    bool open() {
        const auto* codec = avcodec_find_decoder_by_name("dca");
        if (!codec) return false;
        context = avcodec_alloc_context3(codec);
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!context || !packet || !frame) return false;
        context->thread_count = 1;
        context->err_recognition = AV_EF_CRCCHECK | AV_EF_EXPLODE;
        return avcodec_open2(context, codec, nullptr) >= 0;
    }

    DtsPcmResult decode(std::span<const std::uint8_t> bytes, DtsPresentation presentation, bool preroll) {
        const auto unit = inspect_dts_access_unit(bytes, true);
        if (unit.status != DtsProbeStatus::frame_ready)
            return {.error = unit.error.empty() ? "empty DTS access unit" : unit.error,
                    .failure = Failure::framing, .error_offset = unit.byte_offset};
        if (unit.consumed_bytes != bytes.size())
            return {.error = "trailing bytes after DTS access unit", .failure = Failure::framing, .error_offset = unit.consumed_bytes};
        if (const auto error = configure(unit, hd); !error.empty())
            return {.error = error, .failure = Failure::unsupported};
        const auto& asset = unit.hd.assets[0];
        const auto exss = bytes.subspan(unit.exss_offset);
        dts::HeightResult height;
        std::optional<dts::HdObjects> mode;
        if (presentation == DtsPresentation::automatic)
            height = dts::decode_height(asset, exss);
        else if (presentation != DtsPresentation::compatibility_bed)
            mode = dts::decode_hd_objects(asset.xll, exss);
        const auto offset = unit.exss_offset + asset.xll.aligned_tail_offset;
        if (const auto error = mode ? mode->error : height.error; !error.empty())
            return {.error = error, .failure = error.starts_with("unsupported_")
                        ? Failure::unsupported_heights : Failure::heights, .error_offset = offset};
        if (mode && mode->expanded() && presentation != DtsPresentation::hd_expanded_sources)
            return {.error = "DTS-HD extension requires expanded sources", .failure = Failure::unsupported_heights,
                    .error_offset = offset};
        if (presentation == DtsPresentation::hd_mode1_v1 && !mode->mode1_v1())
            return {.error = "DTS-HD extension requires hd_objects_v1", .failure = Failure::unsupported_heights,
                    .error_offset = offset};
        const auto channels = mode ? mode->bed_channels : height.present ? 8u : 0u;
        if (const auto error = check_extension(unit, channels); !error.empty())
            return {.error = error, .failure = Failure::unsupported_heights, .error_offset = offset};
        // FFmpeg 9.0.2 uses the lossy Core during initial multi-set residual
        // recovery. Its public profile and frame flags still describe XLL.
        const auto& xll = unit.hd.assets[0].xll;
        const bool recovering = !context && unit.has_core() && xll.channel_sets > 1 && xll.has_core_residual;
        if (recovering && reference_channels) {
            if (!preroll)
                return {.error = "DTS:X height recovery requires preroll or compatibility_bed", .failure = Failure::unsupported_heights};
            // Keep the validated stream identity. Only the recovery frame
            // lacks the lossless bed required to reverse its height fold.
            height.present = false;
        }
        if (!context && !open()) return {.error = "could not open the FFmpeg dca decoder", .failure = Failure::backend};
        // The validated single Core + ExSS sizes fit an AVPacket. av_new_packet
        // supplies the zero padding libavcodec requires after compressed data.
        if (av_new_packet(packet, static_cast<int>(bytes.size())) < 0)
            return {.error = "could not allocate DTS packet", .failure = Failure::allocation};
        std::memcpy(packet->data, bytes.data(), bytes.size());
        const auto sent = avcodec_send_packet(context, packet);
        av_packet_unref(packet);
        if (sent < 0 || avcodec_receive_frame(context, frame) < 0)
            return {.error = "FFmpeg dca failed to decode the access unit", .failure = Failure::corrupt};
        const auto profile = profile_of(context->profile);
        if (presentation == DtsPresentation::automatic && profile == Profile::hd_ma_x && !reference_channels)
            return {.error = "unverified DTS:X height payload, select compatibility_bed", .failure = Failure::unsupported_heights};
        // A D4 waveform index and a D1 pair member have separate histories.
        if (mode && mode->independent_modes() != independent_modes) {
            previous_position = {};
            independent_modes = mode->independent_modes();
        }
        auto result = copy_frame(*frame, profile, unit, hd, height, mode && !recovering ? &*mode : nullptr,
                                 previous_position);
        // D4 updates the last positional target of each index independently,
        // even during preroll. Intervening coded rows carry no new target.
        // The paired D1 profile ends the interval on a change to coded rows.
        if (mode) {
            if (!independent_modes && !mode->position_mask) previous_position = {};
            for (unsigned i = 0; i < mode->count; ++i)
                if (mode->positional(i)) previous_position[i] = mode->points[i].gains;
        }
        if (result && recovering) result.compatibility_fallback = true;
        if (avcodec_receive_frame(context, frame) != AVERROR(EAGAIN))
            return {.error = "expected one DTS PCM frame per access unit", .failure = Failure::backend};
        return result;
    }
};

DtsDecoder::DtsDecoder(DtsPresentation presentation) : presentation_(presentation) {}
DtsDecoder::~DtsDecoder() = default;
void DtsDecoder::reset() noexcept { state_.reset(); }

DtsPcmResult DtsDecoder::preroll(std::span<const std::uint8_t> bytes) {
    return consume(bytes, true);
}

DtsPcmResult DtsDecoder::decode(std::span<const std::uint8_t> bytes) {
    return consume(bytes, false);
}

DtsPcmResult DtsDecoder::consume(std::span<const std::uint8_t> bytes, bool preroll) {
    if (!state_) state_ = std::make_unique<State>();
    if (state_->failed) return {.error = "DTS decoder requires reset", .failure = Failure::backend};
    state_->failed = true;
    auto result = state_->decode(bytes, presentation_, preroll);
    state_->failed = !result;
    return result;
}

} // namespace ooa
