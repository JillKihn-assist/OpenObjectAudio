// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <variant>
#include <vector>

namespace ooa {

// Bit offsets in OAMD slices and diagnostics are relative to the first payload bit.
struct OamdSlice {
    std::size_t offset{}, bit_count{};
};

enum class OamdSpeaker {
    left,
    right,
    centre,
    lfe,
    left_surround,
    right_surround,
    left_back,
    right_back,
    top_front_left,
    top_front_right,
    top_side_left,
    top_side_right,
    top_back_left,
    top_back_right,
    left_wide,
    right_wide,
    lfe2
};
struct OamdBedSlot {
    unsigned instance{};
    OamdSpeaker speaker{};
    bool operator==(const OamdBedSlot&) const = default;
};
enum class OamdRing { middle, upper, lower, zenith };
struct OamdIsfSlot {
    unsigned format{};
    OamdRing ring{};
    unsigned number{}; // One-based M/U/L/Z label within this ring.
    bool operator==(const OamdIsfSlot&) const = default;
};
struct OamdDynamicSlot {
    unsigned ordinal{}; // Zero-based within the dynamic objects.
    bool operator==(const OamdDynamicSlot&) const = default;
};
using OamdSlot = std::variant<OamdBedSlot, OamdIsfSlot, OamdDynamicSlot>;
enum class OamdBedAssignment { lfe_only, standard, nonstandard };
struct OamdBed {
    OamdBedAssignment assignment{};
    unsigned mask{}; // Transmitted assignment mask for standard/nonstandard beds.
};

struct OamdProgram {
    unsigned object_count{};
    bool dynamic_only{}, lfe_present{}; // lfe_present is the dynamic-only flag.
    unsigned content_description{};     // Four transmitted bits in the general syntax.
    bool distribute_bed_channels{};
    std::vector<OamdBed> beds;
    std::optional<unsigned> isf_format;
    unsigned dynamic_count{};
    OamdSlice reserved_data;
    // Empty when a reserved program category prevents complete identification.
    std::vector<OamdSlot> slots;
};

enum class OamdOrigin {
    signalled,
    defaulted,
    previous_object,
    previous_update,
    missing_predecessor,
    reserved,
    unresolved_extension,
    // A position combines inherited/default coarse coordinates with the
    // current refinement, including a change back to zero refinement.
    precision_update
};

template <class T> struct OamdValue {
    OamdOrigin origin{OamdOrigin::missing_predecessor};
    std::optional<T> value;
};

// Native room/screen values C from §5.2.1, before screen transforms, room-boundary
// projection or trim. The distance multiplier is absent inside the room and may be infinite.
struct OamdPosition {
    std::array<double, 3> coordinates{};
    std::optional<double> distance_factor;
    // Standard-precision inputs to the coordinate equations (signed Z).
    std::array<int, 3> coarse{};
    bool differential{};
};
struct OamdScreen {
    bool referenced{};
    double screen_factor{}, depth_factor{};
};
enum class OamdHorizontalZone {
    all,
    exclude_back,
    exclude_side,
    centre_and_back_only,
    screen_only,
    surround_only
};
struct OamdZones {
    OamdHorizontalZone horizontal{};
    bool elevation{};
};
enum class OamdUpdateMode { defaults, full, reuse, mixed };
struct OamdObjectState {
    bool active{};
    // The uniquely associated divergence extension coded object_div_mode=1
    // for this update and slot, independently of the predecessor's availability.
    bool divergence_reused{};
    OamdUpdateMode basic_mode{}, render_mode{};
    std::optional<unsigned> basic_mask, render_mask; // Packed fields for mixed updates.
    OamdValue<double> gain_db, priority;
    OamdValue<OamdPosition> position;
    OamdValue<OamdZones> zones;
    OamdValue<std::array<double, 3>> size; // Width, depth, height.
    OamdValue<OamdScreen> screen;
    OamdValue<bool> snap;
    OamdValue<double> divergence;
    OamdSlice additional_table_data;
};
struct OamdUpdate {
    unsigned block_offset_factor{}, start_sample{}, ramp_samples{}; // Payload-relative PCM time.
    std::vector<OamdObjectState> objects; // program.slots order, including inactive slots.
};
struct OamdObjects {
    unsigned sample_offset{};
    std::optional<unsigned> reserved;
    std::vector<OamdUpdate> updates;
};

enum class OamdTrimMode { defaults, disabled, custom, reserved };
struct OamdTrimConfig {
    OamdTrimMode mode{};
    std::optional<double> centre_db, surround_db, height_db;
    std::optional<double> balance_top_bottom, balance_listener;
};
struct OamdTrim {
    unsigned warp_mode{}, reserved{};
    OamdTrimMode mode{};
    std::vector<OamdTrimConfig> configs;
    std::vector<bool> disable_for_object; // Empty when per-object overrides are absent.
};
struct OamdExtension {
    std::optional<std::size_t> object_element_index;
    bool divergence_present{}, precision_present{};
    // [block][slot] in the associated OamdObjects, present for each transmitted tool.
    std::vector<std::vector<OamdValue<double>>> divergence;
    std::vector<std::vector<std::array<int, 3>>> precision;
};

struct OamdElement {
    unsigned id{}, alternate_id{}, declared_bytes{};
    bool discard_unknown{}; // Transcoder discard policy (§5.6.4.5).
    OamdSlice body;         // Following alternate ID and discard flag, including element padding.
    std::variant<std::monostate, OamdObjects, OamdTrim, OamdExtension> data;
};
enum class OamdIssue {
    unknown_element,
    reserved_alternate,
    reserved_program_category,
    reserved_isf,
    unverified_nonstandard_order,
    reserved_zone,
    reserved_size,
    reserved_warp,
    reserved_trim,
    reserved_trim_gain,
    reserved_divergence,
    missing_predecessor,
    missing_object_element,
    ambiguous_object_element,
    ambiguous_extension
};
struct OamdDiagnostic {
    OamdIssue issue{};
    std::size_t bit{};
};
struct OamdFrame {
    OamdProgram program;
    bool alternate_ids_present{};
    std::vector<OamdElement> elements;
    std::vector<OamdDiagnostic> issues;
    // Payload bits are owned and packed MSB first from bit zero.
    std::vector<std::uint8_t> payload;
    [[nodiscard]] BitRange range(OamdSlice slice) const noexcept {
        return {payload, slice.offset, slice.bit_count};
    }
};

enum class OamdError {
    none,
    invalid_range,
    truncated,
    unsupported_version,
    inconsistent_program,
    reserved_timing,
    nonzero_padding,
    nonincreasing_update_time
};
struct OamdDecodeResult {
    OamdError error{};
    std::size_t error_bit{}, consumed_bits{}; // Payload-relative; zero consumed on failure.
    OamdFrame frame;
};

// Serial worker, one decoder per programme. A seek, discontinuity or missing
// payload in a required sequence calls for reset(). Returned frames own all data.
class OamdDecoder {
  public:
    [[nodiscard]] OamdDecodeResult decode(BitRange payload);
    void reset() noexcept;

  private:
    std::vector<OamdSlot> previous_slots_;
    std::vector<OamdValue<double>> previous_divergence_;
};

} // namespace ooa
