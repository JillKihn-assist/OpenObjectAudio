// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/emdf.hpp>
#include <ooa/joc_signal_decoder.hpp>
#include <ooa/oamd.hpp>

namespace ooa {

struct JocCarrierInterval {
    std::int64_t applies_at{};
    std::optional<std::int64_t> coverage_end;
};

// Origin of the associated default OAMD payload in the selected programme.
// source_byte_offset locates the actual carrier syncframe. source_bit_offset
// is measured within its normalized (unswapped) bytes.
struct JocBindingOrigin {
    FrameInfo owner;
    std::uint64_t access_unit{}, source_byte_offset{}, source_bit_offset{};
    EmdfPayloadConfig oamd_config;
    bool word_swapped{};
    [[nodiscard]] std::optional<JocCarrierInterval> interval() const noexcept;
};

struct JocRow { std::size_t index{}; };
struct BaseLfe {};
struct JocBoundSlot {
    ElementId element{};
    SignalId signal{};
    OamdSlot slot;
    std::variant<JocRow, BaseLfe> source;
};

struct JocBindingMetadata {
    JocBindingOrigin origin;
    std::int64_t applies_at{}; // Owner start plus the transmitted EMDF offset (zero if absent).
    // Exclusive carrier coverage end. Without a coded duration this profile
    // assumes the owner end for onsets inside it; later onsets have no known end.
    std::optional<std::int64_t> coverage_end;
    OamdFrame native;
    std::vector<JocBoundSlot> slots; // Native update.objects order, including inactive slots.
};

struct JocBoundUpdate {
    std::shared_ptr<const JocBindingMetadata> source;
    std::size_t element_index{}, update_index{};
    std::int64_t start_sample{}, end_sample{};
    // Present when media-time references change a decoded property.
    std::shared_ptr<const OamdUpdate> resolved;
    [[nodiscard]] const OamdUpdate& native() const noexcept;
    [[nodiscard]] const OamdUpdate& effective() const noexcept { return resolved ? *resolved : native(); }
};

// PCM and metadata are owned. IDs are scoped to one continuous programme.
struct JocBoundFrame {
    JocSignalBlock audio;
    std::shared_ptr<const JocBindingMetadata> audio_owner;
    // All carrier intervals intersecting the slice, plus payload onsets in it.
    // Overlapping windows retain each source. An absent coverage_end denotes
    // an onset only; duration of coverage after that onset is unspecified.
    std::vector<std::shared_ptr<const JocBindingMetadata>> payloads;
    // Latest earlier onset for which the wrapper supplied no forward end. This
    // marks uncertainty about coverage even in slices with no known interval.
    std::shared_ptr<const JocBindingMetadata> prior_unknown_coverage;
    // Two last signalled updates strictly before start, then all activations
    // in [start, end). An absent earlier update is unknown, including preroll.
    std::optional<JocBoundUpdate> previous, current;
    std::vector<JocBoundUpdate> updates;
    [[nodiscard]] std::span<const float> samples(SignalId id) const noexcept;
};

enum class JocBindingStatus {
    ok, need_metadata, need_audio, input_closed, end_of_stream,
    invalid_interval, discontinuity, topology_change, unresolved_program,
    too_many_updates, conflicting_time,
    dependent_update_order, incompatible_rows, missing_lfe, unexpected_lfe,
    unsupported_lfe_assignment, incompatible_audio
};
struct JocBindingResult {
    JocBindingStatus status{};
    std::shared_ptr<const JocBoundFrame> frame;
};

// Serial decoder worker. Submit the associated OAMD of a complete 1536-sample
// owner, then bind all its regular signal slices. The first accepted slice
// supplies the signal profile, preroll delay and filter tail for this sequence.
// Metadata stays on the owner's media clock. finish() admits the final tail.
// Epoch, profile, timing, topology or continuity changes require a matching reset.
// Returned frames retain original raw metadata, unapplied gains and PCM.
class JocSceneBinding {
public:
    JocSceneBinding();
    ~JocSceneBinding();
    // Verify the declared native slots against the available reconstructed rows
    // and identified LFE plane before a host prepares its scene configuration.
    [[nodiscard]] static JocBindingStatus check_topology(const OamdFrame& frame, std::size_t rows, bool has_lfe);
    [[nodiscard]] JocBindingStatus submit(JocBindingOrigin origin, const OamdFrame& frame);
    [[nodiscard]] JocBindingResult bind(const JocSignalBlock& block);
    void finish() noexcept;
    void reset() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa
