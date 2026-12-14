// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_decoder.hpp>

#include "ooa_truehd_shim.h"

#include <array>
#include <set>
#include <stdexcept>

namespace ooa {
namespace {

constexpr unsigned channel_label_count = 24;
constexpr float pcm_scale = 1.0F / 8388608.0F; // 2^-23: exact for 24-bit integers.

TrueHdStatus from_shim(std::int32_t code) noexcept {
    switch (code) {
    case OOA_TRUEHD_OK: return TrueHdStatus::ok;
    case OOA_TRUEHD_NEED_INPUT: return TrueHdStatus::need_input;
    case OOA_TRUEHD_INVALID_ARGUMENT: return TrueHdStatus::invalid_argument;
    case OOA_TRUEHD_CORRUPT: return TrueHdStatus::corrupt;
    case OOA_TRUEHD_TRUNCATED: return TrueHdStatus::truncated;
    case OOA_TRUEHD_FAILED: return TrueHdStatus::failed;
    case OOA_TRUEHD_FINISHED: return TrueHdStatus::finished;
    default: return TrueHdStatus::dependency_error;
    }
}

// The OAMD standard bed channel a TrueHD label carries, when it is one.
std::optional<OamdSpeaker> oamd_speaker(TrueHdChannel channel) noexcept {
    switch (channel) {
    case TrueHdChannel::L: return OamdSpeaker::left;
    case TrueHdChannel::R: return OamdSpeaker::right;
    case TrueHdChannel::C: return OamdSpeaker::centre;
    case TrueHdChannel::LFE: return OamdSpeaker::lfe;
    case TrueHdChannel::Ls: return OamdSpeaker::left_surround;
    case TrueHdChannel::Rs: return OamdSpeaker::right_surround;
    case TrueHdChannel::Lb: return OamdSpeaker::left_back;
    case TrueHdChannel::Rb: return OamdSpeaker::right_back;
    case TrueHdChannel::Tfl: return OamdSpeaker::top_front_left;
    case TrueHdChannel::Tfr: return OamdSpeaker::top_front_right;
    case TrueHdChannel::Tsl: return OamdSpeaker::top_side_left;
    case TrueHdChannel::Tsr: return OamdSpeaker::top_side_right;
    case TrueHdChannel::Tbl: return OamdSpeaker::top_back_left;
    case TrueHdChannel::Tbr: return OamdSpeaker::top_back_right;
    case TrueHdChannel::Lw: return OamdSpeaker::left_wide;
    case TrueHdChannel::Rw: return OamdSpeaker::right_wide;
    case TrueHdChannel::LFE2: return OamdSpeaker::lfe2;
    default: return std::nullopt;
    }
}

bool carries_objects(const TrueHdObjectPresentation& p) noexcept {
    return p.dynamic_only || (p.content_description & 4U) != 0;
}

// Binds the program's slots to the object presentation's PCM channels. The
// presentation carries one channel per OAMD object in program order: the bed
// channels the major sync labels, then the dynamic objects.
TrueHdBindingStatus bind(TrueHdMetadata& metadata, const std::vector<TrueHdChannel>& labels, std::size_t channels,
                         const std::optional<TrueHdObjectPresentation>& declared) {
    const auto& program = metadata.native.program;
    const auto& slots = program.slots;
    if (slots.empty() || program.isf_format || program.beds.size() > 1) return TrueHdBindingStatus::unsupported_program;
    if (slots.size() != channels) return TrueHdBindingStatus::channel_count_mismatch;
    if (declared && (declared->dynamic_only != program.dynamic_only ||
                     (program.dynamic_only && declared->lfe_present != program.lfe_present)))
        return TrueHdBindingStatus::bed_mismatch;
    std::size_t beds = 0;
    while (beds < slots.size() && std::holds_alternative<OamdBedSlot>(slots[beds])) ++beds;
    if (beds != labels.size()) return TrueHdBindingStatus::bed_mismatch;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (i < beds) {
            const auto speaker = oamd_speaker(labels[i]);
            if (!speaker || std::get<OamdBedSlot>(slots[i]).speaker != *speaker) return TrueHdBindingStatus::bed_mismatch;
        } else {
            const auto* dynamic = std::get_if<OamdDynamicSlot>(&slots[i]);
            if (!dynamic || dynamic->ordinal != i - beds) return TrueHdBindingStatus::unsupported_program;
        }
    }
    metadata.slots.reserve(slots.size());
    for (std::size_t i = 0; i < slots.size(); ++i)
        metadata.slots.push_back({slots[i], i, SignalId{i + 1}});
    return TrueHdBindingStatus::bound;
}

} // namespace

std::optional<SpeakerRole> truehd_speaker_role(TrueHdChannel channel) noexcept {
    switch (channel) {
    case TrueHdChannel::L: return SpeakerRole::front_left;
    case TrueHdChannel::R: return SpeakerRole::front_right;
    case TrueHdChannel::C: return SpeakerRole::centre;
    case TrueHdChannel::LFE: return SpeakerRole::lfe;
    case TrueHdChannel::Ls: return SpeakerRole::surround_left;
    case TrueHdChannel::Rs: return SpeakerRole::surround_right;
    case TrueHdChannel::Tfl: return SpeakerRole::top_front_left;
    case TrueHdChannel::Tfr: return SpeakerRole::top_front_right;
    case TrueHdChannel::Tsl: return SpeakerRole::top_side_left;
    case TrueHdChannel::Tsr: return SpeakerRole::top_side_right;
    case TrueHdChannel::Tbl: return SpeakerRole::top_rear_left;
    case TrueHdChannel::Tbr: return SpeakerRole::top_rear_right;
    case TrueHdChannel::Lb: return SpeakerRole::rear_left;
    case TrueHdChannel::Rb: return SpeakerRole::rear_right;
    case TrueHdChannel::Cb: return SpeakerRole::back_centre;
    case TrueHdChannel::Tc: return SpeakerRole::top_centre;
    case TrueHdChannel::Lsd: return SpeakerRole::surround_direct_left;
    case TrueHdChannel::Rsd: return SpeakerRole::surround_direct_right;
    case TrueHdChannel::Lw: return SpeakerRole::wide_left;
    case TrueHdChannel::Rw: return SpeakerRole::wide_right;
    case TrueHdChannel::Tfc: return SpeakerRole::top_front_centre;
    case TrueHdChannel::LFE2: return SpeakerRole::lfe2;
    // The crate's Lsc/Rsc pair has no verified speaker identity here.
    case TrueHdChannel::Lsc:
    case TrueHdChannel::Rsc: return std::nullopt;
    }
    return std::nullopt;
}

struct TrueHdDecoder::State {
    struct Handle {
        OoaTrueHd* value{};
        ~Handle() { ooa_truehd_destroy(value); }
    };
    TrueHdConfig config;
    Handle handle;
    OamdDecoder oamd;
    std::shared_ptr<const TrueHdMetadata> latest;
    std::optional<std::uint64_t> epoch;
    bool finished{};
};

TrueHdDecoder::TrueHdDecoder(std::unique_ptr<State> state) : state_(std::move(state)) {}
TrueHdDecoder::~TrueHdDecoder() = default;

std::unique_ptr<TrueHdDecoder> TrueHdDecoder::create(TrueHdConfig config) {
    if (config.presentation > 3) return nullptr;
    auto state = std::make_unique<State>();
    state->config = config;
    state->handle.value = ooa_truehd_create(config.presentation, config.strict_lossless ? 1 : 0);
    if (!state->handle.value) throw std::bad_alloc();
    return std::unique_ptr<TrueHdDecoder>(new TrueHdDecoder(std::move(state)));
}

TrueHdStatus TrueHdDecoder::push(std::span<const std::uint8_t> bytes) {
    return from_shim(ooa_truehd_push(state_->handle.value, bytes.data(), bytes.size()));
}

TrueHdStatus TrueHdDecoder::finish() {
    const auto status = from_shim(ooa_truehd_finish(state_->handle.value));
    if (status == TrueHdStatus::ok) state_->finished = true;
    return status;
}

void TrueHdDecoder::reset() noexcept {
    ooa_truehd_reset(state_->handle.value);
    state_->oamd.reset();
    state_->latest.reset();
    state_->epoch.reset();
    state_->finished = false;
}

std::string TrueHdDecoder::last_error() const {
    const auto size = ooa_truehd_error(state_->handle.value, nullptr, 0);
    if (size == 0) return {};
    std::string message(size + 1, '\0');
    ooa_truehd_error(state_->handle.value, message.data(), message.size());
    message.resize(size);
    return message;
}

TrueHdResult TrueHdDecoder::receive() {
    auto& state = *state_;
    OoaTrueHdFrameInfo info{};
    const auto code = ooa_truehd_next(state.handle.value, &info);
    if (code == OOA_TRUEHD_NEED_INPUT)
        return {state.finished ? TrueHdStatus::end_of_stream : TrueHdStatus::need_input, nullptr};
    if (code != OOA_TRUEHD_OK) return {from_shim(code), nullptr};

    // A new configuration epoch starts the metadata sequence over.
    if (state.epoch != info.epoch) {
        state.oamd.reset();
        state.latest.reset();
        state.epoch = info.epoch;
    }

    auto frame = std::make_shared<TrueHdFrame>();
    frame->access_unit = {info.frame_index, info.byte_offset, info.presentation, info.major_sync != 0,
                          info.configuration_changed != 0, info.is_duplicate != 0, info.gap_before};
    for (std::uint32_t i = 0; i < info.label_count; ++i)
        if (info.labels[i] < channel_label_count) frame->labels.push_back(static_cast<TrueHdChannel>(info.labels[i]));
    if (info.two_channel_modifier <= 3)
        frame->two_channel_mode = static_cast<TrueHdTwoChannelMode>(info.two_channel_modifier);
    const auto& sixteen = info.sixteen_channel;
    if (info.presentation == 3 && sixteen.present)
        frame->object_presentation = TrueHdObjectPresentation{
            sixteen.dyn_object_only != 0, sixteen.lfe_present != 0, sixteen.lfe_only != 0,
            sixteen.content_description, sixteen.isf, sixteen.channel_assignment};

    const std::size_t channels = info.channel_count;
    if (!frame->access_unit.duplicate) {
        SceneFrameData data;
        data.info = {info.epoch, info.sample_rate, static_cast<std::int64_t>(info.start_sample), info.sample_count, {}};
        data.planes.resize(channels);
        for (std::size_t c = 0; c < channels; ++c) {
            auto& plane = data.planes[c];
            plane.id = SignalId{c + 1};
            plane.samples.resize(info.sample_count);
            for (std::size_t s = 0; s < info.sample_count; ++s)
                plane.samples[s] = static_cast<float>(info.pcm[s * 16 + c]) * pcm_scale;
        }
        const bool labelled = !frame->labels.empty() && frame->labels.size() <= channels &&
                              frame->labels.size() == info.label_count;
        const bool stereo = channels != 2 || info.presentation == 3 ||
                            frame->two_channel_mode == TrueHdTwoChannelMode::stereo;
        if (labelled && stereo) {
            DirectSpeakers bed;
            std::set<SpeakerRole> roles;
            for (std::size_t c = 0; c < frame->labels.size(); ++c) {
                const auto role = truehd_speaker_role(frame->labels[c]);
                if (!role || !roles.insert(*role).second) {
                    bed.layout.clear();
                    break;
                }
                bed.layout.push_back({*role, std::nullopt, 0});
                bed.signals.push_back(SignalId{c + 1});
            }
            if (!bed.layout.empty()) data.elements.push_back({ElementId{1}, std::move(bed)});
        }
        auto created = SceneFrame::create(data);
        if (!created) return {TrueHdStatus::corrupt, nullptr};
        frame->scene = std::move(created.frame);
    }

    for (std::uint32_t index = 0; index < info.oamd_count; ++index) {
        OoaTrueHdOamd payload{};
        if (ooa_truehd_oamd(state.handle.value, index, &payload) != OOA_TRUEHD_OK) continue;
        auto metadata = std::make_shared<TrueHdMetadata>();
        metadata->access_unit = info.frame_index;
        metadata->byte_offset = info.byte_offset;
        metadata->epoch = info.epoch;
        if (payload.has_sample_offset) metadata->evolution_sample_offset = payload.sample_offset;
        if (payload.has_duration) metadata->evolution_duration = payload.duration;
        metadata->applies_at = static_cast<std::int64_t>(info.start_sample) + payload.sample_offset;
        const std::span<const std::uint8_t> bytes{payload.bytes, payload.size};
        auto decoded = state.oamd.decode({bytes, 0, bytes.size() * 8});
        metadata->parse_error = decoded.error;
        if (decoded.error != OamdError::none) {
            metadata->binding = TrueHdBindingStatus::metadata_error;
        } else {
            metadata->native = std::move(decoded.frame);
            metadata->binding = bind(*metadata, frame->labels, channels, frame->object_presentation);
        }
        state.latest = metadata;
        frame->payloads.push_back(std::move(metadata));
    }

    frame->metadata = state.latest;
    if (info.presentation != 3)
        frame->binding = TrueHdBindingStatus::not_object_presentation;
    else if (state.latest)
        frame->binding = state.latest->binding;
    else if (frame->object_presentation && carries_objects(*frame->object_presentation))
        frame->binding = TrueHdBindingStatus::awaiting_metadata;
    else
        frame->binding = TrueHdBindingStatus::channel_based;
    return {TrueHdStatus::ok, std::move(frame)};
}

} // namespace ooa
