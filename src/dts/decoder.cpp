// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_decoder.hpp>
#include <ooa/dts_access_unit.hpp>
#include "hd_unfold.hpp"
#include "speaker_masks.hpp"
#include "xll_bed.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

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

using dts::HdLayout;

bool fell_back(Profile profile, const DtsFrame& core, unsigned components) noexcept {
    if (components & 0x200)
        return profile != Profile::hd_ma && profile != Profile::hd_ma_x && profile != Profile::hd_ma_x_imax;
    if (components & 0x100) return profile != Profile::express;
    if (components & 0x0e0) return profile != Profile::hd_hra;
    return core.extension_present && profile == Profile::core;
}

struct Channel {
    AVChannel id;
    dts::HdSpeaker speaker;
};

// Output order is independent of libavcodec's native order (backs before sides).
constexpr Channel order[] = {
    {AV_CHAN_FRONT_LEFT, dts::hd_speaker(SpeakerRole::front_left)},
    {AV_CHAN_FRONT_RIGHT, dts::hd_speaker(SpeakerRole::front_right)},
    {AV_CHAN_FRONT_CENTER, dts::hd_speaker(SpeakerRole::centre)},
    {AV_CHAN_LOW_FREQUENCY, dts::hd_speaker(SpeakerRole::lfe)},
    {AV_CHAN_SIDE_LEFT, dts::hd_speaker(SpeakerRole::side_left)},
    {AV_CHAN_SIDE_RIGHT, dts::hd_speaker(SpeakerRole::side_right)},
    {AV_CHAN_BACK_LEFT, dts::hd_speaker(SpeakerRole::rear_left)},
    {AV_CHAN_BACK_RIGHT, dts::hd_speaker(SpeakerRole::rear_right)},
    {AV_CHAN_BACK_CENTER, dts::hd_speaker(SpeakerRole::back_centre)},
    {AV_CHAN_FRONT_LEFT_OF_CENTER, dts::hd_speaker(SpeakerRole::front_left_of_centre)},
    {AV_CHAN_FRONT_RIGHT_OF_CENTER, dts::hd_speaker(SpeakerRole::front_right_of_centre)},
    {AV_CHAN_TOP_FRONT_LEFT, dts::hd_speaker(SpeakerRole::top_front_left)},
    {AV_CHAN_TOP_FRONT_RIGHT, dts::hd_speaker(SpeakerRole::top_front_right)},
    {AV_CHAN_TOP_FRONT_CENTER, dts::hd_speaker(SpeakerRole::top_front_centre)},
    {AV_CHAN_TOP_CENTER, dts::hd_speaker(SpeakerRole::top_centre)},
    {AV_CHAN_TOP_BACK_LEFT, dts::hd_speaker(SpeakerRole::top_rear_left)},
    {AV_CHAN_TOP_BACK_RIGHT, dts::hd_speaker(SpeakerRole::top_rear_right)},
    {AV_CHAN_TOP_BACK_CENTER, dts::hd_speaker(SpeakerRole::top_rear_centre)},
};

template <class T>
void interleave(const std::uint8_t* data, float scale, DtsPcmResult& output, std::size_t channel) {
    const auto* samples = reinterpret_cast<const T*>(data);
    for (std::size_t i = 0; i < output.frames; ++i)
        output.pcm[i * output.channels + channel] = static_cast<float>(samples[i]) * scale;
}

DtsPcmResult copy_frame(const AVFrame& frame, Profile profile, const DtsAccessUnitResult& unit,
                        HdLayout hd, unsigned reference_channels, bool fixed, bool recovering) {
    if (frame.decode_error_flags || (frame.flags & AV_FRAME_FLAG_CORRUPT))
        return {.error = "corrupt DTS output", .failure = Failure::corrupt};
    if (profile == Profile::unknown || frame.ch_layout.order != AV_CHANNEL_ORDER_NATIVE)
        return {.error = "unsupported DTS decoder output", .failure = Failure::unsupported};
    DtsPcmResult output;
    output.profile = profile;
    output.compatibility_fallback = fell_back(profile, unit.core, unit.hd.assets[0].component_mask);
    output.frames = static_cast<unsigned>(frame.nb_samples);
    output.sample_rate = static_cast<unsigned>(frame.sample_rate);
    output.channels = static_cast<unsigned>(frame.ch_layout.nb_channels);
    if (!hd.matches(unit, output.frames, output.sample_rate))
        return {.error = "DTS access unit duration mismatch", .failure = Failure::corrupt};
    if (output.compatibility_fallback) hd = {}; // The extension's speaker map no longer applies.
    if (hd.channels && output.channels != hd.channels)
        return {.error = "DTS-HD decoded channel count mismatch", .failure = Failure::corrupt};
    if (reference_channels) {
        const auto layout = reference_channels == 8 ? AV_CH_LAYOUT_7POINT1 : AV_CH_LAYOUT_5POINT1;
        if (output.compatibility_fallback || (fixed && profile != Profile::hd_ma_x) ||
            frame.ch_layout.u.mask != layout || frame.sample_rate != 48000 ||
            frame.format != AV_SAMPLE_FMT_S32P)
            return {.error = "DTS:X extension requires its matching 48 kHz lossless bed",
                    .failure = Failure::unsupported_heights};
    }

    // DCA aliases Ls/Rs and Lss/Rss to AV_CHAN_SIDE_*. A direct XLL
    // assignment can disambiguate them even when ExSS omits its mask.
    if (!output.compatibility_fallback && !recovering) {
        if (const auto mask = dts::immediate_xll_mask(unit.hd.assets[0])) {
            const unsigned groups = dts::xll_speaker_groups(mask);
            if (!groups || (hd.groups && groups != hd.groups))
                return {.error = "unsupported or inconsistent XLL speaker assignment", .failure = Failure::unsupported};
            hd.groups = groups;
        }
    }
    const bool sides = hd.groups ? (hd.groups & 0x800) != 0
                                 : (frame.ch_layout.u.mask & AV_CH_BACK_LEFT) != 0;
    unsigned groups = 0;
    output.pcm.resize(static_cast<std::size_t>(output.frames) * output.channels);
    for (auto [id, channel] : order) {
        const auto index = av_channel_layout_index_from_channel(&frame.ch_layout, id);
        if (index < 0) continue;
        if (!sides && channel.group == 0x800) {
            channel = dts::hd_speaker(id == AV_CHAN_SIDE_LEFT ? SpeakerRole::surround_left
                                                              : SpeakerRole::surround_right);
        }
        groups |= channel.group;
        const auto* data = frame.extended_data[index];
        const auto dest = output.speakers.size();
        switch (frame.format) {
        case AV_SAMPLE_FMT_FLTP: interleave<float>(data, 1.f, output, dest); break;
        case AV_SAMPLE_FMT_S16P: interleave<std::int16_t>(data, 0x1p-15f, output, dest); break;
        case AV_SAMPLE_FMT_S32P: interleave<std::int32_t>(data, 0x1p-31f, output, dest); break;
        default: return {.error = "unsupported DTS PCM format", .failure = Failure::unsupported};
        }
        output.speakers.push_back(channel.role);
    }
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
    dts::HdUnfold unfold;
    dts::XllBuffer xll_buffer;
    bool fixed_core_history{};
    bool failed{};

    ~State() {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&context);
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
        auto unit = inspect_dts_access_unit(bytes, true);
        if (unit.status != DtsProbeStatus::frame_ready)
            return {.error = unit.error.empty() ? "empty DTS access unit" : unit.error,
                    .failure = Failure::framing, .error_offset = unit.byte_offset};
        if (unit.consumed_bytes != bytes.size())
            return {.error = "trailing bytes after DTS access unit", .failure = Failure::framing, .error_offset = unit.consumed_bytes};
        if (unit.core.in_exss)
            return {.error = "embedded DTS-HD Core requires the native reader", .failure = Failure::unsupported};
        if (const auto error = configure_hd(unit, hd); !error.empty())
            return {.error = error, .failure = Failure::unsupported};
        auto exss = bytes.subspan(unit.exss_offset);
        auto& asset = unit.asset();
        bool waiting = false;
        // DCA buffers the original packets itself. Match the extension to
        // the bed due now, even when the signalled sync is for a future AU.
        const bool automatic = presentation == DtsPresentation::automatic;
        // Once a plain bed is established, DCA owns its complete history.
        // Joining its smoothing period partway would miss earlier prefetch.
        const bool heights = hd.channels == 8 && !unfold.bed_only() &&
            (xll_buffer.synced() || dts::height_prefix(asset.xll) || (preroll && !asset.xll.navi_bytes));
        const bool resolve = automatic ? heights : presentation != DtsPresentation::compatibility_bed;
        if (resolve && asset.component_mask == 0x201) {
            // On cold entry DCA tries byte zero before the declared offset.
            // The directory has already verified four bytes at that offset.
            const auto& component = asset.components[0];
            if (!xll_buffer.synced() && component.sync_offset &&
                !std::memcmp(exss.data() + component.byte_offset, "\x41\xa2\x95\x47", 4))
                return {.error = "ambiguous initial DTS:X sync", .failure = Failure::unsupported_heights,
                        .error_offset = unit.exss_offset + component.byte_offset};
            try {
                const auto due = xll_buffer.select(asset, exss);
                if (due.switched)
                    return {.error = "DTS:X stream changed, reset or select compatibility_bed",
                            .failure = Failure::unsupported_heights};
                exss = due.frame;
            } catch (std::string_view error) {
                return dts::packet_failure(error);
            }
            waiting = exss.empty();
            if (waiting) asset.xll = {};
        }
        dts::HdExtension extension;
        // An initial Core preroll primes DCA without committing to a bed layout.
        if (!waiting || !preroll) {
            if (auto error = unfold.prepare(unit, exss, hd, presentation, extension)) {
                if (exss.data() != bytes.data() + unit.exss_offset) error->error_offset = 0;
                return *error;
            }
            if (unfold.bed_only() && xll_buffer.synced()) xll_buffer = {};
        }
        // DCA forces lossy multi-set recovery without previous fixed-point
        // Core history, even when its public profile still describes XLL.
        const auto& xll = asset.xll;
        const bool recovering = !fixed_core_history && unit.has_core() && xll.channel_sets > 1 && xll.has_core_residual;
        if (recovering && unfold.has_reference() && !preroll)
            return {.error = "DTS:X height recovery requires preroll or compatibility_bed",
                    .failure = Failure::unsupported_heights};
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
        if (waiting && !fell_back(profile, unit.core, asset.component_mask))
            return {.error = "DCA and XLL disagree on initial decoding delay",
                    .failure = Failure::unsupported_heights};
        fixed_core_history = unit.has_core() && (asset.component_mask & 0x200) && profile != Profile::express;
        if (automatic && profile == Profile::hd_ma_x && !unfold.has_reference())
            return {.error = "unverified DTS:X height payload, select compatibility_bed", .failure = Failure::unsupported_heights};
        const auto reference = !recovering && unfold.has_reference() ? hd.channels : 0;
        auto bed = copy_frame(*frame, profile, unit, hd, reference, extension.fixed.present, recovering);
        auto result = unfold.apply(std::move(bed), unit, extension, recovering);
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
