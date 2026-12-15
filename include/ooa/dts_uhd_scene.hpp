// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_uhd_directory.hpp>
#include <ooa/dts_uhd_objects.hpp>
#include <ooa/scene_frame.hpp>

namespace ooa {

enum class DtsUhdSceneStage { timeline, metadata, audio, binding };

// TS 103 491 V1.2.1 Table 7-5 and §7.5.2.2 disagree on the dB origin.
// Strict leaves explicit tables to inspect_unscaled until a rule is chosen.
enum class DtsUhdScale { strict, table_25, text_19 };

// TS 103 491 Table 4-2 specifies contiguous XLL waveforms. Mask order
// is an explicit encoder convention for multichannel type 0 objects.
enum class DtsUhdBedOrder { strict, mask };

// Reader-wide offsets for active interactive objects. Degrees are
// positive left/up. The special attenuation -200 dB selects mute.
struct DtsUhdAdjustment {
    unsigned object_id{};
    double gain_db{}, azimuth_delta{}, elevation_delta{};
};

struct DtsUhdSceneResult {
    std::string_view error{};
    std::shared_ptr<const SceneFrame> frame{};
    DtsUhdSceneStage stage{DtsUhdSceneStage::binding}; // Failing step on error.
    DtsUhdObjectFrame metadata{}; // Includes inactive sources, sound fields and groups in the decoded presentations.
    std::uint32_t selectable_mask{}, presentation_mask{}; // Wire-index bits.
    std::optional<unsigned> presentation_index{}; // Empty for explicit object IDs.
    unsigned waveform_count{}; // All XLL waveforms before programme selection.
    std::bitset<256> catalogue_ids{}; // Packed IDs in skipped object-list presentations.
    explicit operator bool() const noexcept { return frame != nullptr; }
};

// Serial worker. Supply directories from DtsUhdDirectoryProbe in decode
// order. The caller sets the PCM timeline in samples within epoch. Start
// with a sync frame after reset, failure or discontinuity. Objects and
// type 7 points sharing an XLL waveform have the same SignalId and
// distinct ElementIds. The physical ramp carries the unit direction.
// Point geometry preserves non-unit distances and linked source screens.
// Active sources require an explicit smoothing code.
// A 512-tick step spans 512, 1024 or 2048 PCM samples at 1x, 2x
// or 4x the FTOC clock rate, respectively.
//
// ElementId = 1 + 256 * object ID + source index.
// SignalId  = 1 + 256 * logical audio chunk index + XLL channel index.
// Types 0 and 4 use source index zero for the element. A type 0 bed
// binds gain-adjusted signals 65537 + 256 * object ID + mask ordinal.
// Type 4 SN3D planes
// (65537 + 256 * object ID + ACN) contain the adapted and gain-adjusted
// harmonics. The original XLL planes remain available for other objects.
// Point sources apply linear gain once through
// their PhysicalRamp. Inactive objects contribute no scene elements.
// Within an active type 7 object, temporarily inactive source indices
// retain their ElementId with zero target gain for the smoothing filter.
class DtsUhdSceneDecoder {
public:
    DtsUhdSceneDecoder() = default;
    // Choose either stream-wide IDs or an ordinal among selectable
    // presentations. With neither, play the first selectable presentation.
    // Copies adjustments. Throws std::invalid_argument for invalid values or duplicate IDs.
    explicit DtsUhdSceneDecoder(std::bitset<256> selected, DtsUhdIndexWidth width = DtsUhdIndexWidth::automatic,
                                DtsUhdScale scale = DtsUhdScale::strict,
                                std::optional<std::uint32_t> presentation = std::nullopt,
                                DtsUhdNewPoints new_points = DtsUhdNewPoints::strict,
                                DtsUhdBedOrder bed_order = DtsUhdBedOrder::strict,
                                std::span<const DtsUhdAdjustment> adjustments = {});
    [[nodiscard]] DtsUhdScale scale() const noexcept { return scale_; }
    [[nodiscard]] DtsUhdSceneResult decode(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                           std::int64_t start_sample);
    // Validate and bind one preceding AU on its own zero-based clock.
    // Use the same first_sample for all preroll AUs and the first decode.
    [[nodiscard]] DtsUhdSceneResult preroll(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                            std::int64_t first_sample);
    // Diagnostics only. Exposes the source scene before presentation
    // scaling, including tables whose dB interpretation is unresolved.
    [[nodiscard]] DtsUhdSceneResult inspect_unscaled(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                                      std::int64_t start_sample);
    // Fork the current prediction history at the same next PCM sample.
    [[nodiscard]] DtsUhdSceneDecoder clone(std::uint64_t epoch) const;
    void reset() noexcept;

private:
    enum class Mode { decode, preroll, inspect_unscaled };
    DtsUhdSceneResult read(const DtsUhdDirectory&, std::uint64_t, std::int64_t, Mode);
    std::string_view read_metadata(const DtsUhdDirectory&, DtsUhdSceneResult&);
    // Logical waveform slots can be reused for another object at a sync
    // boundary even if the original object ID remains active.
    struct MixBinding {
        unsigned presentation, chunk, first, count, bed_mask; // Zero mask for points and HOA.
        bool operator==(const MixBinding&) const = default;
    };
    std::map<ElementId, MixBinding> mix_bindings_;
    std::vector<DtsUhdObjects> readers_;
    std::uint32_t participating_{}; // APs matched at least once in this sync interval.
    std::bitset<256> selected_;
    DtsUhdIndexWidth width_{};
    DtsUhdScale scale_{};
    std::optional<std::uint32_t> ordinal_;
    DtsUhdNewPoints new_points_{};
    DtsUhdBedOrder bed_order_{};
    std::vector<DtsUhdAdjustment> adjustments_;
    std::uint64_t epoch_{};
    std::optional<std::int64_t> next_sample_;
};

} // namespace ooa
