// SPDX-License-Identifier: Apache-2.0
#include <ooa/oamd.hpp>
#include "oamd_isf_format.hpp"
#include "oamd_references.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <utility>

namespace ooa {
namespace {

struct Failure {
    OamdError error;
    std::size_t bit;
};

class Syntax {
  public:
    explicit Syntax(BitReader reader) : bits_(reader) {}
    unsigned read(unsigned n) {
        std::uint64_t value;
        if (!bits_.read(n, value)) truncated();
        return static_cast<unsigned>(value);
    }
    unsigned extended(unsigned width, unsigned extra) {
        const auto value = read(width);
        return value == (1U << width) - 1 ? value + read(extra) : value;
    }
    unsigned element_bytes() {
        // §5.5.1 initializes num_group to 1 before its separate first read.
        unsigned value{};
        for (unsigned group = 0;; ++group) {
            value += read(4);
            const bool more = read(1);
            if (!more || group == 4) return value + 1;
            value = (value + 1) * 16;
        }
    }
    OamdSlice take(std::size_t count) {
        const auto start = position();
        if (!bits_.skip(count)) truncated();
        return {start, count};
    }
    std::size_t position() const { return bits_.position(); }
    std::size_t remaining() const { return bits_.remaining_bits(); }
    void padding() {
        while (remaining()) {
            const auto bit = position();
            if (read(1)) throw Failure{OamdError::nonzero_padding, bit};
        }
    }

  private:
    [[noreturn]] void truncated() const { throw Failure{OamdError::truncated, position() + remaining()}; }
    BitReader bits_;
};

void issue(OamdFrame& frame, OamdIssue code, std::size_t bit) {
    frame.issues.push_back({code, bit});
}

// Arrays are transmitted index 0 first. V1.2.1 Tables 11a, 12, 13, 30 and 31
// number elements in the reverse direction to the V1.1.1 integer masks.
bool array_flag(unsigned field, unsigned width, unsigned index) {
    return (field & (1U << (width - 1 - index))) != 0;
}

using Speaker = OamdSpeaker;
// Packed mask bit 0 first, as in the speaker assignment example (§5.2.1.4)
// and V1.1.1 Tables 10–11. V1.2.1 Tables 12–13 list this order top to bottom.
constexpr std::array<Speaker, 17> nonstandard{Speaker::left,
                                              Speaker::right,
                                              Speaker::centre,
                                              Speaker::lfe,
                                              Speaker::left_surround,
                                              Speaker::right_surround,
                                              Speaker::left_back,
                                              Speaker::right_back,
                                              Speaker::top_front_left,
                                              Speaker::top_front_right,
                                              Speaker::top_side_left,
                                              Speaker::top_side_right,
                                              Speaker::top_back_left,
                                              Speaker::top_back_right,
                                              Speaker::left_wide,
                                              Speaker::right_wide,
                                              Speaker::lfe2};
struct LabelGroup {
    Speaker first;
    std::optional<Speaker> second;
};
constexpr std::array<LabelGroup, 10> standard{{{Speaker::left, Speaker::right},
                                               {Speaker::centre, {}},
                                               {Speaker::lfe, {}},
                                               {Speaker::left_surround, Speaker::right_surround},
                                               {Speaker::left_back, Speaker::right_back},
                                               {Speaker::top_front_left, Speaker::top_front_right},
                                               {Speaker::top_side_left, Speaker::top_side_right},
                                               {Speaker::top_back_left, Speaker::top_back_right},
                                               {Speaker::left_wide, Speaker::right_wide},
                                               {Speaker::lfe2, {}}}};

void read_bed(Syntax& s, OamdFrame& f, unsigned instance) {
    auto& p = f.program;
    OamdBed bed;
    const auto add = [&](Speaker speaker) { p.slots.emplace_back(OamdBedSlot{instance, speaker}); };
    if (s.read(1)) {
        bed.assignment = OamdBedAssignment::lfe_only;
        add(Speaker::lfe);
    } else if (s.read(1)) {
        bed.assignment = OamdBedAssignment::standard;
        bed.mask = s.read(10);
        for (unsigned i = 0; i < standard.size(); ++i) {
            if (!(bed.mask & (1U << i))) continue;
            add(standard[i].first);
            if (standard[i].second) add(*standard[i].second);
        }
    } else {
        bed.assignment = OamdBedAssignment::nonstandard;
        const auto mask_bit = s.position();
        bed.mask = s.read(17);
        // §5.6.1.1.5 says "index 0"; V1.1.1 gives the opposite slot order.
        if (std::popcount(bed.mask) > 1) issue(f, OamdIssue::unverified_nonstandard_order, mask_bit);
        for (unsigned i = 0; i < nonstandard.size(); ++i)
            if (bed.mask & (1U << i)) add(nonstandard[i]);
    }
    p.beds.push_back(bed);
}

void read_program(Syntax& s, OamdFrame& frame) {
    auto& p = frame.program;
    const auto count_bit = s.position();
    p.object_count = s.extended(5, 7) + 1;
    p.dynamic_only = s.read(1);
    bool unknown_count = false;
    if (p.dynamic_only) {
        p.lfe_present = s.read(1);
        // §§5.6.0.5–.6 and §5.6.4.8: the sole speaker-anchored slot precedes dynamics.
        if (p.lfe_present) p.slots.emplace_back(OamdBedSlot{0, Speaker::lfe});
        p.dynamic_count = p.object_count - unsigned(p.lfe_present);
        if (p.dynamic_count == 0) throw Failure{OamdError::inconsistent_program, count_bit};
    } else {
        const auto description_bit = s.position();
        p.content_description = s.read(4);
        if (array_flag(p.content_description, 4, 3)) {
            p.distribute_bed_channels = s.read(1);
            const unsigned count = s.read(1) ? s.read(3) + 2 : 1;
            for (unsigned bed = 0; bed < count; ++bed) read_bed(s, frame, bed);
        }
        if (array_flag(p.content_description, 4, 2)) {
            const auto bit = s.position();
            const auto format = s.read(3);
            p.isf_format = format;
            if (format >= detail::isf_rings.size()) {
                issue(frame, OamdIssue::reserved_isf, bit);
                unknown_count = true;
            } else {
                for (unsigned ring = 0; ring < 4; ++ring)
                    for (unsigned n = 1; n <= detail::isf_rings[format][ring]; ++n)
                        p.slots.emplace_back(OamdIsfSlot{format, static_cast<OamdRing>(ring), n});
            }
        }
        if (array_flag(p.content_description, 4, 1)) p.dynamic_count = s.extended(5, 7) + 1;
        if (array_flag(p.content_description, 4, 0)) {
            p.reserved_data = s.take(8 * (s.read(4) + 1));
            issue(frame, OamdIssue::reserved_program_category, description_bit);
            unknown_count = true;
        }
    }
    for (unsigned n = 0; n < p.dynamic_count; ++n) p.slots.emplace_back(OamdDynamicSlot{n});
    if (p.slots.size() > p.object_count || (!unknown_count && p.slots.size() != p.object_count))
        throw Failure{OamdError::inconsistent_program, count_bit};
    if (p.slots.size() != p.object_count || (p.isf_format && *p.isf_format >= detail::isf_rings.size()))
        p.slots.clear();
}

OamdObjects timing(Syntax& s, unsigned objects) {
    constexpr unsigned offsets[]{8, 16, 18, 24};
    constexpr unsigned indexed_ramps[]{32,   64,   128,  256,  320,  480,  1000, 1001,
                                       1024, 1600, 1601, 1602, 1920, 2000, 2002, 2048};
    OamdObjects result;
    const auto offset_bit = s.position();
    switch (s.read(2)) {
    case 1:
        result.sample_offset = offsets[s.read(2)];
        break;
    case 2:
        result.sample_offset = s.read(5);
        break;
    case 3:
        throw Failure{OamdError::reserved_timing, offset_bit};
    }
    result.updates.resize(s.read(3) + 1);
    std::optional<unsigned> previous_factor;
    for (auto& update : result.updates) {
        const auto factor_bit = s.position();
        update.block_offset_factor = s.read(6);
        if (previous_factor && update.block_offset_factor <= *previous_factor)
            throw Failure{OamdError::nonincreasing_update_time, factor_bit};
        previous_factor = update.block_offset_factor;
        update.start_sample = result.sample_offset + 32 * update.block_offset_factor;
        const auto ramp = s.read(2);
        constexpr unsigned fixed[]{0, 512, 1536};
        update.ramp_samples = ramp < 3 ? fixed[ramp] : s.read(1) ? indexed_ramps[s.read(4)] : s.read(11);
        update.objects.resize(objects);
    }
    if (!s.read(1)) result.reserved = s.read(5);
    return result;
}

template <class T> OamdValue<T> inherited(const OamdValue<T>& source, OamdOrigin origin) {
    return {source.value ? origin : source.origin, source.value};
}
constexpr auto defaults = OamdOrigin::defaulted;
constexpr auto coded = OamdOrigin::signalled;
constexpr double inf = std::numeric_limits<double>::infinity();

void basic_info(Syntax& s, OamdObjectState& state, bool has_neighbor) {
    if (state.basic_mode == OamdUpdateMode::defaults) {
        state.gain_db = {defaults, -inf};
        state.priority = {defaults, 0};
        return;
    }
    if (state.basic_mode == OamdUpdateMode::reuse) return;
    const auto mask = state.basic_mode == OamdUpdateMode::full ? 3 : s.read(2);
    if (state.basic_mode == OamdUpdateMode::mixed) state.basic_mask = mask;
    if (array_flag(mask, 2, 1)) {
        switch (s.read(2)) {
        case 0:
            state.gain_db = {coded, 0};
            break;
        case 1:
            state.gain_db = {coded, -inf};
            break;
        case 2: {
            const int bits = static_cast<int>(s.read(6));
            state.gain_db = {coded, (bits < 15 ? 15.0 : 14.0) - bits};
            break;
        }
        case 3:
            if (has_neighbor) state.gain_from_previous_object = true;
            else state.gain_db = {defaults, 0};
            break;
        }
    }
    if (array_flag(mask, 2, 0)) {
        const bool use_default = s.read(1);
        state.priority =
            use_default ? OamdValue<double>{defaults, 1} : OamdValue<double>{coded, s.read(5) / 32.0};
    }
}

void refine(OamdPosition& p, const std::array<int, 3>& fifths) {
    for (unsigned axis = 0; axis < 3; ++axis) {
        const double divisor = axis == 2 ? 15 : 62;
        double value = (p.coarse[axis] + fifths[axis] / 5.0) / divisor;
        if (p.differential)
            value = std::clamp(value, axis == 2 ? -1.0 : 0.0, 1.0);
        else if (axis != 2)
            value = std::min(1.0, value);
        p.coordinates[axis] = value;
    }
}

void position(Syntax& s, OamdObjectState& state, bool first_block) {
    constexpr double distances[]{1.1, 1.3, 1.6, 2.0,  2.5,  3.2, 4.0,  5.0,
                                 6.3, 7.9, 10,  12.6, 15.8, 20,  25.1, 50.1};
    OamdPosition p;
    p.differential = !first_block && s.read(1);
    if (p.differential) {
        auto& delta = state.position_delta.emplace();
        for (int& axis : delta.axes) {
            const int bits = static_cast<int>(s.read(3));
            axis = bits >= 4 ? bits - 8 : bits;
        }
    } else {
        p.coarse[0] = static_cast<int>(s.read(6));
        p.coarse[1] = static_cast<int>(s.read(6));
        const int sign = s.read(1) ? 1 : -1;
        p.coarse[2] = sign * static_cast<int>(s.read(4));
    }
    if (s.read(1)) p.distance_factor = s.read(1) ? inf : distances[s.read(4)];
    if (state.position_delta) {
        state.position_delta->distance_factor = p.distance_factor;
    } else {
        refine(p, {});
        state.position = {coded, p};
    }
}

void render_info(Syntax& s, OamdFrame& f, OamdObjectState& state, bool first_block) {
    if (state.render_mode == OamdUpdateMode::defaults) {
        state.position = {defaults, OamdPosition{{.5, .5, 0}, {}, {31, 31, 0}, false}};
        state.zones = {defaults, OamdZones{OamdHorizontalZone::all, true}};
        state.size = {defaults, std::array<double, 3>{}};
        state.screen = {defaults, OamdScreen{}};
        state.snap = {defaults, false};
        return;
    }
    if (state.render_mode == OamdUpdateMode::reuse) return;
    // Table 31 assigns position to array index 3; §5.5.11 prints mirrored indices.
    // This mapping preserves the explicit V1.1.1 §5.5.11 packed mask.
    const auto mask = state.render_mode == OamdUpdateMode::full ? 15 : s.read(4);
    if (state.render_mode == OamdUpdateMode::mixed) state.render_mask = mask;
    if (array_flag(mask, 4, 3)) position(s, state, first_block);
    if (array_flag(mask, 4, 2)) {
        const auto bit = s.position();
        const auto zone = s.read(3);
        const bool elevation = s.read(1);
        if (zone <= 5)
            state.zones = {coded, OamdZones{static_cast<OamdHorizontalZone>(zone), elevation}};
        else {
            issue(f, OamdIssue::reserved_zone, bit);
            state.zones = {OamdOrigin::reserved, {}};
        }
    }
    if (array_flag(mask, 4, 1)) {
        std::array<double, 3> size{};
        const auto bit = s.position();
        const auto code = s.read(2);
        if (code == 1) size.fill(s.read(5) / 31.0);
        if (code == 2)
            for (double& axis : size) axis = s.read(5) / 31.0;
        if (code == 3) {
            issue(f, OamdIssue::reserved_size, bit);
            state.size = {OamdOrigin::reserved, {}};
        } else
            state.size = {coded, size};
    }
    if (array_flag(mask, 4, 0)) {
        OamdScreen screen;
        screen.referenced = s.read(1);
        if (screen.referenced) {
            constexpr double depths[]{.25, .5, 1, 2};
            screen.screen_factor = (s.read(3) + 1) / 8.0;
            screen.depth_factor = depths[s.read(2)];
        }
        state.screen = {coded, screen};
    }
    state.snap = {coded, bool(s.read(1))};
}

OamdUpdateMode mode(Syntax& s, bool present, bool first) {
    if (!present) return OamdUpdateMode::defaults;
    return first ? OamdUpdateMode::full : static_cast<OamdUpdateMode>(s.read(2));
}

OamdObjects read_objects(Syntax& s, OamdFrame& f) {
    auto result = timing(s, f.program.object_count);
    for (unsigned slot = 0; slot < f.program.object_count; ++slot) {
        const bool dynamic = std::holds_alternative<OamdDynamicSlot>(f.program.slots[slot]);
        for (unsigned b = 0; b < result.updates.size(); ++b) {
            auto& objects = result.updates[b].objects;
            auto& state = objects[slot];
            const auto* old = b ? &result.updates[b - 1].objects[slot] : nullptr;
            state.active = !s.read(1);
            state.basic_mode = mode(s, state.active, b == 0);
            basic_info(s, state, slot != 0);
            state.render_mode = mode(s, state.active && dynamic, b == 0);
            render_info(s, f, state, b == 0);
            detail::resolve_oamd_references(state, old, slot ? &objects[slot - 1] : nullptr);
            state.divergence = {defaults, 0};
            if (s.read(1)) state.additional_table_data = s.take(8 * (s.read(4) + 1));
        }
    }
    return result;
}

OamdTrim read_trim(Syntax& s, OamdFrame& f) {
    OamdTrim trim;
    const auto warp_bit = s.position();
    trim.warp_mode = s.read(2);
    if (trim.warp_mode >= 2) issue(f, OamdIssue::reserved_warp, warp_bit);
    trim.reserved = s.read(2);
    const auto mode_bit = s.position();
    trim.mode = static_cast<OamdTrimMode>(s.read(2));
    if (trim.mode == OamdTrimMode::reserved) issue(f, OamdIssue::reserved_trim, mode_bit);
    if (trim.mode == OamdTrimMode::custom) {
        // The shared NUM_TRIM_CONFIGS constant is defined in TS 103 190-2
        // V1.2.1 §6.3.9.10.4; TS 103 420 §5.5.12 uses the same syntax.
        trim.configs.resize(9);
        for (auto& config : trim.configs) {
            if (s.read(1)) continue;
            if (s.read(1)) {
                config.mode = OamdTrimMode::disabled;
                continue;
            }
            config.mode = OamdTrimMode::custom;
            const auto present = s.read(5);
            constexpr double levels[]{6,  3,    1.5, .75,   -.75, -1.5,  -3,  -4.5,
                                      -6, -7.5, -9,  -10.5, -12,  -13.5, -16, -36};
            if (array_flag(present, 5, 4)) config.centre_db = levels[s.read(4)];
            const auto level = [&]() -> std::optional<double> {
                const auto bit = s.position();
                const auto code = s.read(4);
                if (code >= 4) return levels[code];
                issue(f, OamdIssue::reserved_trim_gain, bit);
                return {};
            };
            if (array_flag(present, 5, 3)) config.surround_db = level();
            if (array_flag(present, 5, 2)) config.height_db = level();
            const auto balance = [&]() {
                const double sign = s.read(1) ? 1 : -1;
                return sign * (s.read(4) + 1) / 16.0;
            };
            if (array_flag(present, 5, 1)) config.balance_top_bottom = balance();
            if (array_flag(present, 5, 0)) config.balance_listener = balance();
        }
    }
    if (s.read(1)) {
        for (unsigned slot = 0; slot < f.program.object_count; ++slot)
            trim.disable_for_object.push_back(s.read(1));
    }
    return trim;
}

OamdValue<double> divergence(Syntax& s, OamdFrame& f, const OamdValue<double>* previous, bool& reused) {
    if (!s.read(1)) return {defaults, 0};
    const auto mode_bit = s.position();
    const auto div_mode = s.read(2);
    if (div_mode == 0) {
        constexpr double table[]{.500755, .608529, .704833, 1};
        return {coded, table[s.read(2)]};
    }
    if (div_mode == 1) {
        reused = true;
        if (previous && previous->value) return inherited(*previous, OamdOrigin::previous_update);
        if (previous && previous->origin != OamdOrigin::missing_predecessor) return *previous;
        issue(f, OamdIssue::missing_predecessor, mode_bit);
        return {};
    }
    const auto code_bit = s.position();
    const auto code = s.read(6); // §5.5.14 defines the width for modes 2 and 3.
    if (div_mode == 3 || code == 0) {
        issue(f, OamdIssue::reserved_divergence, div_mode == 3 ? mode_bit : code_bit);
        return {OamdOrigin::reserved, {}};
    }
    // §5.6.6.3.4, Table 42. Code 1 denotes zero.
    constexpr double values[]{
        0,       .004026, .00716,  .012731, .020173, .028485, .04021,  .050582, .063601, .079914, .100299,
        .125666, .140532, .157027, .175282, .195417, .217536, .241718, .268002, .296377, .326766, .359017,
        .392895, .428081, .464184, .500755, .537316, .573389, .608529, .642346, .674524, .704833, .733123,
        .75932,  .783416, .805451, .825506, .843686, .860112, .874914, .888222, .900168, .910875, .920461,
        .929035, .936698, .943544, .949656, .955112, .95998,  .964322, .968195, .974729, .979923, .98405,
        .98733,  .989935, .992874, .994955, .996817, .99821,  .998993, 1};
    return {coded, values[code - 1]};
}

OamdExtension read_extension(Syntax& s, OamdFrame& f, std::size_t owner,
                             const std::vector<OamdValue<double>>& history) {
    auto& updates = std::get<OamdObjects>(f.elements[owner].data).updates;
    OamdExtension ext;
    ext.object_element_index = owner;
    ext.divergence_present = s.read(1);
    if (ext.divergence_present) {
        ext.divergence.resize(updates.size(),
                              std::vector<OamdValue<double>>(f.program.object_count, {defaults, 0}));
        for (unsigned slot = 0; slot < f.program.object_count; ++slot) {
            const auto* previous = history.empty() ? nullptr : &history[slot];
            for (unsigned b = 0; b < updates.size(); ++b) {
                auto& value = ext.divergence[b][slot];
                auto& object = updates[b].objects[slot];
                if (object.active && std::holds_alternative<OamdDynamicSlot>(f.program.slots[slot]))
                    value = divergence(s, f, previous, object.divergence_reused);
                previous = &value;
            }
        }
    }
    ext.precision_present = s.read(1);
    if (ext.precision_present) {
        ext.precision.resize(updates.size(), std::vector<std::array<int, 3>>(f.program.object_count));
        for (unsigned slot = 0; slot < f.program.object_count; ++slot) {
            for (unsigned b = 0; b < updates.size(); ++b) {
                auto& state = updates[b].objects[slot];
                if (!state.active || !std::holds_alternative<OamdDynamicSlot>(f.program.slots[slot]))
                    continue;
                if (!s.read(1)) continue;
                const auto present = s.read(3);
                auto& fifths = ext.precision[b][slot];
                constexpr int refinements[]{1, 2, -1, -2};
                for (unsigned axis = 0; axis < 3; ++axis)
                    if (array_flag(present, 3, 2 - axis)) fifths[axis] = refinements[s.read(2)];
            }
        }
    }
    return ext;
}

void read_directory(Syntax& s, OamdFrame& f) {
    f.alternate_ids_present = s.read(1);
    const auto count = s.extended(4, 5);
    for (unsigned n = 0; n < count; ++n) {
        OamdElement el;
        const auto id_bit = s.position();
        el.id = s.read(4);
        if (el.id != 1 && el.id != 2 && el.id != 5) issue(f, OamdIssue::unknown_element, id_bit);
        el.declared_bytes = s.element_bytes();
        const auto total = s.take(el.declared_bytes * 8U);
        Syntax header(*BitReader::from_range(f.range(total)));
        const auto alt_bit = header.position();
        if (f.alternate_ids_present) el.alternate_id = header.read(4);
        el.discard_unknown = header.read(1);
        el.body = header.take(header.remaining());
        if (el.alternate_id != 0) issue(f, OamdIssue::reserved_alternate, alt_bit);
        f.elements.push_back(std::move(el));
    }
    s.padding();
}

// Table 29 reuses coarse position, while §5.6.6.4.2 independently defaults
// untransmitted precision bits to zero in each update. The origin describes
// the resulting position after both operations.
void apply_precision(OamdObjectState& state, const OamdValue<OamdPosition>* previous) {
    auto& position = state.position;
    if (!state.precision_fifths) {
        if (position.value) {
            const auto& p = *position.value;
            state.base_without_precision = {
                position.origin, OamdStandardPosition{p.coarse, p.distance_factor, p.differential}};
        } else {
            state.base_without_precision = {position.origin, {}};
        }
        position = {OamdOrigin::unresolved_extension, {}};
        return;
    }
    if (!position.value) return;
    refine(*position.value, *state.precision_fifths);
    if (*state.precision_fifths != std::array<int, 3>{}) {
        if (position.origin != coded) position.origin = OamdOrigin::precision_update;
    } else if (position.origin == OamdOrigin::previous_update && previous && previous->value &&
               position.value->coordinates != previous->value->coordinates) {
        position.origin = OamdOrigin::precision_update;
    }
}

std::vector<OamdValue<double>> parse_elements(OamdFrame& f, const std::vector<OamdValue<double>>& history,
                                               bool& next_unique) {
    std::vector<std::size_t> owners, extensions;
    for (std::size_t i = 0; i < f.elements.size(); ++i) {
        auto& el = f.elements[i];
        if (el.alternate_id) continue; // No alternate presentation semantics assigned in Table 27.
        Syntax s(*BitReader::from_range(f.range(el.body)));
        switch (el.id) {
        case 1:
            if (f.program.slots.empty()) continue;
            el.data = read_objects(s, f);
            owners.push_back(i);
            break;
        case 2:
            el.data = read_trim(s, f);
            break;
        case 5:
            extensions.push_back(i);
            continue;
        default:
            continue;
        }
        s.padding();
    }
    const OamdExtension* div = nullptr;
    const OamdExtension* precision = nullptr;
    bool ambiguous_div = false;
    bool ambiguous_precision = false;
    for (const auto i : extensions) {
        auto& el = f.elements[i];
        Syntax s(*BitReader::from_range(f.range(el.body)));
        if (owners.size() != 1) {
            // If divergence is present, its unknown block shape also hides
            // the following precision flag. Without divergence both flags are readable.
            const bool has_div = s.read(1);
            const bool may_have_precision = has_div || s.read(1);
            if (!may_have_precision) {
                el.data = OamdExtension{};
                s.padding();
            } else {
                issue(f,
                      owners.empty() ? OamdIssue::missing_object_element
                                     : OamdIssue::ambiguous_object_element,
                      el.body.offset);
                ambiguous_div |= has_div;
                ambiguous_precision = true;
            }
            continue;
        }
        el.data = read_extension(s, f, owners.front(), history);
        s.padding();
        const auto& ext = std::get<OamdExtension>(el.data);
        if ((div && ext.divergence_present) || (precision && ext.precision_present))
            issue(f, OamdIssue::ambiguous_extension, el.body.offset);
        if (ext.divergence_present) {
            ambiguous_div |= div != nullptr;
            div = &ext;
        }
        if (ext.precision_present) {
            ambiguous_precision |= precision != nullptr;
            precision = &ext;
        }
    }
    if (owners.empty()) {
        if (!ambiguous_div) return history;
        next_unique = false;
        std::vector<OamdValue<double>> next(f.program.slots.size(), {defaults, 0});
        for (std::size_t slot = 0; slot < next.size(); ++slot)
            if (std::holds_alternative<OamdDynamicSlot>(f.program.slots[slot]))
                next[slot] = {OamdOrigin::unresolved_extension, {}};
        return next;
    }

    next_unique = owners.size() == 1 && !ambiguous_div;
    std::vector<OamdValue<double>> next;
    for (auto owner : owners) {
        auto& updates = std::get<OamdObjects>(f.elements[owner].data).updates;
        for (unsigned b = 0; b < updates.size(); ++b) {
            for (unsigned slot = 0; slot < f.program.object_count; ++slot) {
                auto& state = updates[b].objects[slot];
                if (!state.active || !std::holds_alternative<OamdDynamicSlot>(f.program.slots[slot]))
                    continue;
                if (ambiguous_div) {
                    state.divergence = {OamdOrigin::unresolved_extension, {}};
                    state.divergence_reused = false;
                } else if (div)
                    state.divergence = div->divergence[b][slot];
                if (ambiguous_precision || precision) {
                    if (ambiguous_precision) state.precision_fifths.reset();
                    else state.precision_fifths = precision->precision[b][slot];
                    const auto* previous = b ? &updates[b - 1].objects[slot].position : nullptr;
                    apply_precision(state, previous);
                }
            }
        }
        const auto& last = updates.back().objects;
        if (next.empty()) {
            for (const auto& object : last) next.push_back(object.divergence);
        } else {
            // Multiple candidate elements can agree on a known final value.
            // Only a slot with disagreeing candidates loses that history.
            for (std::size_t slot = 0; slot < next.size(); ++slot)
                if (next[slot].value != last[slot].divergence.value)
                    next[slot] = {OamdOrigin::unresolved_extension, {}};
        }
    }
    return next;
}

std::vector<std::uint8_t> pack_payload(BitRange payload, BitReader reader) {
    const auto bytes = payload.bit_count / 8;
    if (payload.start_bit % 8 == 0 && payload.bit_count % 8 == 0) {
        const auto span = payload.bytes.subspan(payload.start_bit / 8, bytes);
        return {span.begin(), span.end()};
    }
    std::vector<std::uint8_t> out;
    out.reserve(bytes + (payload.bit_count % 8 != 0));
    while (reader.remaining_bits()) {
        const auto width = static_cast<unsigned>(std::min<std::size_t>(8, reader.remaining_bits()));
        std::uint64_t value{};
        (void)reader.read(width, value);
        out.push_back(static_cast<std::uint8_t>(value << (8 - width)));
    }
    return out;
}

} // namespace

OamdValue<OamdStandardPosition> OamdObjectState::standard_position() const noexcept {
    if (!precision_fifths) return base_without_precision;
    if (!position.value) return {position.origin, {}};
    const auto& p = *position.value;
    const auto origin =
        position.origin == OamdOrigin::precision_update
            ? (render_mode == OamdUpdateMode::defaults ? defaults : OamdOrigin::previous_update)
            : position.origin;
    return {origin, OamdStandardPosition{p.coarse, p.distance_factor, p.differential}};
}

void detail::resolve_oamd_references(OamdObjectState& state, const OamdObjectState* previous,
                                     const OamdObjectState* neighbor) {
    const auto reuses = [](OamdUpdateMode mode, std::optional<unsigned> mask, unsigned bit) {
        return mode == OamdUpdateMode::reuse || (mode == OamdUpdateMode::mixed && mask && !(*mask & bit));
    };
    constexpr auto prior = OamdOrigin::previous_update;
    if (state.gain_from_previous_object)
        state.gain_db = neighbor ? inherited(neighbor->gain_db, OamdOrigin::previous_object)
                                 : OamdValue<double>{defaults, 0};
    if (!previous) return;
    if (reuses(state.basic_mode, state.basic_mask, 1)) state.gain_db = inherited(previous->gain_db, prior);
    if (reuses(state.basic_mode, state.basic_mask, 2)) state.priority = inherited(previous->priority, prior);
    const auto render = [&](unsigned bit) { return reuses(state.render_mode, state.render_mask, bit); };
    if (render(2)) state.zones = inherited(previous->zones, prior);
    if (render(4)) state.size = inherited(previous->size, prior);
    if (render(8)) state.screen = inherited(previous->screen, prior);
    if (state.render_mode == OamdUpdateMode::reuse) state.snap = inherited(previous->snap, prior);
    if (!render(1) && !state.position_delta) return;

    auto base = inherited(previous->standard_position(), prior);
    if (base.value) {
        auto& p = *base.value;
        if (const auto& delta = state.position_delta) {
            for (unsigned axis = 0; axis < 3; ++axis) {
                if (p.differential)
                    p.coarse[axis] = std::clamp(p.coarse[axis], axis == 2 ? -15 : 0, axis == 2 ? 15 : 62);
                p.coarse[axis] += delta->axes[axis];
            }
            p.differential = true;
            const auto current = state.standard_position();
            p.distance_factor = current.value ? current.value->distance_factor : delta->distance_factor;
            base.origin = coded;
        }
        state.position = {base.origin, OamdPosition{{}, p.distance_factor, p.coarse, p.differential}};
    } else {
        state.position = {base.origin, {}};
    }
    apply_precision(state, &previous->position);
}

OamdDecodeResult OamdDecoder::decode(BitRange payload) {
    OamdDecodeResult result;
    const auto view = BitReader::from_range(payload);
    if (!view) {
        result.error = OamdError::invalid_range;
        return result;
    }
    try {
        OamdFrame frame;
        frame.payload = pack_payload(payload, *view);
        Syntax s(*BitReader::from_range(frame.range({0, payload.bit_count})));
        if (s.extended(2, 3) != 0) throw Failure{OamdError::unsupported_version, 0};
        read_program(s, frame);
        read_directory(s, frame);
        if (payload.bit_count % 8) throw Failure{OamdError::truncated, payload.bit_count};
        const std::vector<OamdValue<double>> empty;
        const bool same_slots = previous_slots_ == frame.program.slots;
        frame.unique_divergence_predecessor = same_slots && previous_divergence_unique_;
        bool next_unique = frame.unique_divergence_predecessor;
        auto next = parse_elements(frame, same_slots ? previous_divergence_ : empty, next_unique);
        previous_slots_ = frame.program.slots;
        previous_divergence_ = std::move(next);
        previous_divergence_unique_ = next_unique;
        result.frame = std::move(frame);
        result.consumed_bits = payload.bit_count;
    } catch (const Failure& failure) {
        result.error = failure.error;
        result.error_bit = failure.bit;
    }
    return result;
}

void OamdDecoder::reset() noexcept {
    previous_slots_.clear();
    previous_divergence_.clear();
    previous_divergence_unique_ = false;
}

} // namespace ooa
