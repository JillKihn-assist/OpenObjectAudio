// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/joc_scene_binding.hpp>
#include <ffmpeg_eac3_decoder.hpp>
#include <joc_payload_selection.hpp>

namespace ooa {

enum class DecoderStatus {
    ok, need_input, need_output, end, config_changed, invalid_argument, invalid_state,
    unsupported, binding_unresolved, corrupt, truncated, limit_exceeded, dependency_error, out_of_memory
};
enum class DecoderInputMode { access_unit, byte_stream };
enum class DecoderIntent { inspect, base_audio, complete_scene };
enum class DecoderStage { input, framing, base, carrier, joc, oamd, reconstruction, binding, timeline };
struct DecoderDiagnostic {
    DecoderStatus status{};
    DecoderStage stage{};
    int detail{}; // The stage's native parser, worker or backend status.
    std::uint64_t epoch{};
    std::optional<std::uint64_t> byte_offset, bit_offset, access_unit;
    std::optional<std::int64_t> sample;
    std::optional<Eac3DecodeDiagnostic> backend;
};
struct DecoderTime {
    std::int64_t ticks{}, num{1}, den{1};
};
struct DecoderSessionConfig {
    DecoderInputMode input_mode{DecoderInputMode::access_unit};
    DecoderIntent intent{DecoderIntent::base_audio};
    std::uint64_t initial_epoch{};
    unsigned source_id{}; // Native independent substream ID, 0–7. The presentation ID is source_id + 1.
    JocClipGainInterpretation clip_gain{JocClipGainInterpretation::encoded_downmix};
};
struct DecoderTables {
    JocCodebooks codebooks;
    std::span<const float, 640> window;
};
struct DecoderInput {
    std::span<const std::uint8_t> bytes;
    std::uint64_t epoch{};
    std::optional<std::uint64_t> byte_offset;
    std::optional<DecoderTime> pts, dts;
};
struct DecoderPushResult {
    DecoderStatus status{};
    std::size_t consumed_bytes{};
};
struct DecoderStreamConfig {
    std::uint64_t config_id{}, presentation_id{1}, access_unit{}, byte_offset{};
    unsigned source_id{};
    std::int64_t start_sample{};
    std::optional<DecoderTime> media_time;
    std::uint32_t sample_rate{};
    SpeakerLayout base_layout;
    std::vector<OamdSlot> slots;
    std::optional<unsigned> downmix_config;
    std::optional<JocSignalProfile> signal_profile;
    std::optional<JocSignalTiming> signal_timing;
    std::uint32_t max_frame_samples{}, signal_count{}, element_count{};
};
struct DecoderSessionFrame {
    FrameInfo info;
    std::uint64_t sequence{}, config_id{}, presentation_id{1};
    unsigned source_id{};
    std::optional<DecoderTime> media_time; // Media time of the first output sample.
    std::shared_ptr<const DecodedBaseFrame> base; // Also owns native blobs and the source group's PCM.
    std::shared_ptr<const JocBoundFrame> bound;  // Present for reconstructed output.
    std::optional<DecoderTime> source_pts, source_dts; // Most recent supplied group anchor within the owning AU.
    Eac3DecoderOptions base_options;
    JocCarrierStatus carrier{};
    bool strict_wrapper{};
    std::optional<JocCarrierTiming> carrier_timing;
    std::optional<unsigned> downmix_config, clip_gain_x, clip_gain_y;
    JocClipGainInterpretation clip_gain_interpretation{};
    std::optional<JocBindingOrigin> inspect_origin;
    std::optional<JocCarrierPayload> inspect_oamd_source, inspect_joc_source;
    std::shared_ptr<const OamdFrame> inspect_native;
    std::shared_ptr<const JocDecodedFrame> inspect_parameters;
    std::optional<OamdError> inspect_oamd_error;
    std::optional<JocDecodeError> inspect_joc_error;
    // Source bit positions within the respective normalized owner syncframes.
    std::optional<std::uint64_t> inspect_oamd_error_bit, inspect_joc_error_bit;
    std::optional<double> applied_clip_gain; // Target linear reconstruction scale.
};
struct DecoderReceiveResult {
    DecoderStatus status{};
    std::shared_ptr<const DecoderSessionFrame> frame;
};

// Worker-thread API. All returned frames own their PCM and source metadata.
// An omitted source offset continues the elementary-stream byte clock (initially zero).
class DecoderSession {
public:
    static std::pair<DecoderStatus, std::unique_ptr<DecoderSession>>
        create(DecoderSessionConfig config, std::optional<DecoderTables> tables = {});
    ~DecoderSession();
    [[nodiscard]] DecoderPushResult push(DecoderInput input);
    [[nodiscard]] DecoderReceiveResult receive();
    [[nodiscard]] DecoderStatus finish() noexcept;
    [[nodiscard]] DecoderStatus reset(std::uint64_t new_epoch);
    [[nodiscard]] const DecoderStreamConfig* pending_config() const noexcept;
    [[nodiscard]] DecoderStatus accept_config(std::uint64_t config_id, std::uint64_t new_epoch);
    [[nodiscard]] const DecoderDiagnostic& diagnostic() const noexcept;

private:
    struct State;
    explicit DecoderSession(std::unique_ptr<State>);
    std::unique_ptr<State> state_;
};
} // namespace ooa
