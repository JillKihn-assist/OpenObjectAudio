// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_objects.hpp>

#include "uhd_fields.hpp"
#include "spatial_codes.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cmath>
#include <utility>

namespace ooa {
namespace {

using namespace std::string_view_literals;
constexpr auto truncated = "short_dts_uhd_object_metadata"sv;
constexpr auto bad_index = "invalid_dts_uhd_source_index"sv;
constexpr unsigned group_start = 224;

using IndexWidth = DtsUhdIndexWidth;

struct Fields {
    BitReader bits;
    IndexWidth index_width{};

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw truncated;
        return static_cast<unsigned>(value);
    }

    unsigned id() { return read(read(1) ? 8 : 4); }

    unsigned variable(std::array<unsigned, 4> widths) {
        const auto value = dts::variable(bits, widths);
        if (!value) throw truncated;
        return *value;
    }

    // TS 103 491 §5.2.3.2. Presence persists for the lifetime of the
    // object. Only azimuth requires a first code without an update flag.
    std::optional<unsigned> update(bool first, bool& present, unsigned width,
                                   bool predefined = true) {
        if (first) present = read(1) != 0;
        if (present && ((first && !predefined) || read(1))) return read(width);
        return {};
    }
};

// §5.2.2.1: the three dB grids meet at -30 and -15 dB. Code 54 denotes
// the equal-power coefficient, quantized from 1/sqrt(2), in Q15.
double gain_for(unsigned code) {
    if (code > 60) throw "invalid_dts_uhd_object_gain"sv;
    return code ? dts::gain_q15(code) / 32768.0 : 0.0;
}

struct Source {
    bool radius{}, azimuth{}, elevation{};
    DtsUhdPoint point;

    // §7.8.11.28. Angles are signed Q1 degrees on a 1.5-degree grid.
    void position(Fields& f, bool first, bool composite) {
        // Tables 7-34 and 7-35: descriptor 17 tags each source once.
        if (first && composite && f.read(3) != 0)
            throw "unsupported_dts_uhd_renderer_source"sv;
        if (const auto r = f.update(first, radius, 6)) {
            const double distance = (*r - 32.0) / 8;
            point.radius = *r <= 32 ? *r / 32.0 : 1 + distance * distance;
        }
        if (const auto a = f.update(first, azimuth, 8, false))
            point.azimuth_degrees = dts::azimuth_degrees(*a);
        if (const auto e = f.update(first, elevation, 7))
            point.elevation_degrees = dts::elevation_degrees(*e);
    }
};

struct Object {
    bool fixed{}, active{}, multipoint{}, composite{}, gain_present{}, smoothing_present{};
    unsigned chunk{}, first_waveform{};
    double gain{1.0};
    std::optional<unsigned> smoothing;
    std::vector<Source> sources;

    // Tables 7-22 and 7-23: type 6 has one point per waveform. Type 7
    // carries a single waveform and signals its point count at each update.
    void definition(Fields& f) {
        const auto representation = f.read(3);
        if (representation != 6 && representation != 7) throw "unsupported_dts_uhd_representation"sv;
        multipoint = representation == 7;
        f.read(3); // Importance
        if (f.read(1)) {
            const auto type = f.read(f.read(1) ? 3 : 5);
            if (type > 19) throw "unsupported_dts_uhd_object_type"sv;
            composite = type == 17;
        }
        chunk = f.variable({1, 4, 4, 8});
        first_waveform = f.variable({3, 3, 4, 8});
        if (f.read(1)) throw "unsupported_dts_uhd_object_loudness"sv;
        if (f.read(1)) throw "unsupported_dts_uhd_interaction"sv;
        const auto count = multipoint ? 1u : f.variable({1, 3, 3, 4}) + 1;
        // An XLL chunk holds at most two 16-channel sets (Table 4-2).
        if (chunk > 255 || first_waveform + count > 32) throw "invalid_dts_uhd_object_navigation"sv;
        if (f.read(2)) throw "unsupported_dts_uhd_renderer_config"sv;
        if (!multipoint) sources.resize(count);
    }

    void positions(Fields& f, bool first) {
        if (!multipoint) {
            for (auto& source : sources) source.position(f, first, composite);
            return;
        }
        const auto count = f.variable({2, 3, 4, 5}) + 1;
        if (first) sources.resize(count);
        else if (count > sources.size()) throw "unsupported_dts_uhd_source_count_change"sv;

        // Table 7-32. Only powers of two distinguish the two width
        // conventions. In automatic mode the caller checks both parses.
        if (f.index_width == IndexWidth::automatic && std::has_single_bit(count))
            f.index_width = IndexWidth::last_index;
        const auto width = std::bit_width(f.index_width == IndexWidth::count ? count : count - 1);
        // Clear membership while retaining the original presence bits.
        for (auto& source : sources) source.point.active = false;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned index = f.read(width);
            if (index >= sources.size() || sources[index].point.active) throw bad_index;
            sources[index].position(f, first, composite);
            sources[index].point.active = true;
        }
    }

    // Tables 7-32 and 7-34. An omitted point inherits the *last* point,
    // including across frames. Inherited static objects consume no bits.
    void append(unsigned id, Fields& f, bool inherited, DtsUhdObjectFrame& out) {
        const bool start = sources.empty();
        if (!inherited) {
            if (!f.read(1)) throw "unsupported_dts_uhd_renderer_type"sv;
            if (start) fixed = f.read(1) != 0;
            active = f.read(1) != 0;
            if (start) definition(f);
        }
        const auto base = out.sources.size();
        for (unsigned offset = 0; offset < out.duration_ticks; offset += 512) {
            const bool first = start && !offset;
            if (!inherited && (first || f.read(1))) {
                if (fixed && !first) throw "unsupported_dts_uhd_static_update"sv;
                if (const auto code = f.update(first, gain_present, 6)) gain = gain_for(*code);
                positions(f, first);
            }
            for (unsigned i = 0; i < sources.size(); ++i) {
                if (offset == 0) {
                    const auto waveform = multipoint ? first_waveform : first_waveform + i;
                    auto& source = out.sources.emplace_back(DtsUhdSource{id, i, chunk, waveform, active});
                    source.points.reserve(out.duration_ticks / 512);
                }
                auto point = sources[i].point;
                point.tick_offset = offset;
                point.gain = gain;
                out.sources[base + i].points.push_back(point);
            }
        }
        if (!inherited) {
            if (const auto code = f.update(start, smoothing_present, 5)) smoothing = *code;
            if (f.read(1) && !f.bits.skip(f.variable({7, 9, 11, 13}) + 1)) throw truncated;
        }
        for (auto i = base; i < out.sources.size(); ++i) out.sources[i].smoothing_code = smoothing;
    }
};

// §§7.8.8–9. A group has no waveform or renderer header. The list and
// its default mask persist independently between updates.
struct Group {
    bool fixed{}, active{};
    std::vector<unsigned> members;
    std::uint32_t mask{};

    void read(Fields& f) {
        const bool start = members.empty();
        if (start) fixed = f.read(1) != 0;
        active = f.read(1) != 0;
        const bool replace = start || f.read(1);
        if (replace) {
            const auto count = f.variable({1, 3, 3, 4}) + 1;
            if (count > 32) throw "invalid_dts_uhd_group_size"sv;
            members.resize(count);
            for (auto& member : members) member = f.id();
        }
        if (replace || f.read(1)) mask = f.read(static_cast<unsigned>(members.size()));
        if (f.read(1) && !f.bits.skip(f.variable({5, 7, 9, 11}) + 1)) throw truncated;
    }
};

} // namespace

struct DtsUhdObjects::State {
    unsigned duration_ticks{};
    IndexWidth index_width{};
    std::array<Object, group_start> objects{};
    std::array<Group, 256 - group_start> groups{};
    std::vector<unsigned> group_order;
    std::bitset<256> explicit_active;
    std::optional<DtsUhdScaleCodes> presentation_scale;

    bool fixed(unsigned id) const {
        return id < group_start ? objects[id].fixed : groups[id - group_start].fixed;
    }

    void resolve(std::vector<unsigned> packed, const std::bitset<256>& listed,
                 bool has_chunk, const std::bitset<256>* selection, DtsUhdObjectFrame& result) {
        // Static groups are omitted from the predictive directory. Insert
        // them after their surviving predecessors, not at stale numeric
        // offsets: new groups can precede a parent's existing children.
        auto slot = packed.begin();
        for (auto id : group_order) {
            if (listed[id]) {
                const auto it = std::find(slot, packed.end(), id);
                if (it != packed.end()) slot = it + 1;
            } else if (fixed(id)) {
                slot = packed.insert(slot, id) + 1;
            } else {
                if (!has_chunk) throw "missing_dts_uhd_object_metadata"sv;
                groups[id - group_start] = {};
            }
        }
        group_order = std::move(packed);
        if (group_order.empty() && !selection) return;

        // §7.8.11.1: an object named by any group ignores its standalone
        // default. Resolve into a per-frame copy so that a later membership
        // change can reveal that default again.
        std::bitset<256> available, active;
        for (const auto& source : result.sources) {
            available.set(source.object_id);
            active.set(source.object_id, source.active);
        }
        for (auto id : group_order) {
            const auto& group = groups[id - group_start];
            for (auto member : group.members) {
                if (!available[member]) throw "invalid_dts_uhd_group_reference"sv;
                if (member < group_start) active.reset(member);
            }
            active.set(id, group.active);
            available.set(id);
        }

        // Tables 6-7, 7-2: an explicit list replaces all defaults before
        // expansion. ID lookup also covers inherited static entries when
        // a predictive frame omits or reorders them.
        if (selection) active = *selection;

        // Table 7-3: evaluate parents before children. The first encoded
        // reference takes the low bit. Both true and false overwrite.
        for (auto it = group_order.rbegin(); it != group_order.rend(); ++it) {
            if (!active[*it]) continue;
            const auto& group = groups[*it - group_start];
            for (unsigned bit = 0; bit < group.members.size(); ++bit)
                active.set(group.members[bit], (group.mask >> bit) & 1U);
        }
        for (auto& source : result.sources) source.active = active[source.object_id];
        result.groups.reserve(group_order.size());
        for (auto id : group_order) {
            const auto& group = groups[id - group_start];
            result.groups.push_back({id, group.fixed, group.active, active[id], group.mask, group.members});
        }
    }

    DtsUhdObjectFrame decode(Fields& f, std::span<const std::uint8_t> ids, bool sync, bool selectable,
                             std::optional<std::uint32_t> mask,
                             const std::bitset<256>& selected,
                             std::unique_ptr<State>* checkpoint) {
        DtsUhdObjectFrame result{.duration_ticks = duration_ticks};
        std::bitset<256> seen;
        std::vector<unsigned> packed;
        const bool has_chunk = !ids.empty();
        if (has_chunk) {
            if (sync && selectable) {
                // Table 7-5 interleaves presence flags and five-bit codes.
                // All flags clear selects decoder-derived scaling.
                DtsUhdScaleCodes codes{};
                for (auto& code : codes)
                    if (f.read(1)) code = f.read(5);
                if (std::any_of(codes.begin(), codes.end(), [](auto code) { return code.has_value(); }))
                    presentation_scale = codes;
                if (f.read(1)) throw "unsupported_dts_uhd_distributed_metadata"sv;
            }
            if (sync) {
                if (f.read(1)) throw "unsupported_dts_uhd_studio_metadata"sv;
            } else if (checkpoint) {
                // Only new objects or registered type 7 objects can introduce
                // a source index. Ordinary type 6 motion updates stay in place.
                const auto may_index = [&](unsigned id) {
                    return id < group_start && (objects[id].multipoint || objects[id].sources.empty());
                };
                if (std::any_of(ids.begin(), ids.end(), may_index))
                    *checkpoint = std::make_unique<State>(*this);
            }
            for (unsigned i = 0; i < ids.size(); ++i) {
                const auto id = ids[i];
                if (seen[id] || fixed(id)) throw "duplicate_dts_uhd_object"sv;
                // Table 7-2 addresses the packed list, including groups.
                // Omitted static IDs retain their last transmitted flag.
                if (mask) explicit_active.set(id, i < 32 && ((*mask >> i) & 1u));
                if (id < group_start) {
                    objects[id].append(id, f, false, result);
                } else {
                    auto& group = groups[id - group_start];
                    group.read(f);
                    for (auto member : group.members)
                        if (!seen[member] && !fixed(member)) throw "invalid_dts_uhd_group_reference"sv;
                    packed.push_back(id);
                }
                seen.set(id);
            }
            // §6.3.7 permits reserved fields before the chunk boundary.
        }
        for (unsigned id = 0; id < objects.size(); ++id) {
            auto& object = objects[id];
            if (seen[id] || object.sources.empty()) continue;
            if (object.fixed) object.append(id, f, true, result);
            else if (has_chunk) object = {}; // Table 7-16: deregister missing dynamic IDs.
            else throw "missing_dts_uhd_object_metadata"sv;
        }
        const auto* selection = selected.any() ? &selected : mask ? &explicit_active : nullptr;
        resolve(std::move(packed), seen, has_chunk, selection, result);
        result.index_width = index_width = f.index_width;
        result.presentation_scale = presentation_scale;
        return result;
    }
};

DtsUhdObjects::DtsUhdObjects() = default;
DtsUhdObjects::DtsUhdObjects(std::bitset<256> selected, DtsUhdIndexWidth width)
    : selected_(selected), width_(width) {}
DtsUhdObjects::DtsUhdObjects(const DtsUhdObjects& other)
    : selected_(other.selected_), width_(other.width_), state_(other.state_ ? std::make_unique<State>(*other.state_) : nullptr) {}
DtsUhdObjects::~DtsUhdObjects() = default;
DtsUhdObjects::DtsUhdObjects(DtsUhdObjects&&) noexcept = default;
DtsUhdObjects& DtsUhdObjects::operator=(DtsUhdObjects&&) noexcept = default;

void DtsUhdObjects::reset() noexcept { state_.reset(); }

DtsUhdObjectFrame DtsUhdObjects::parse(std::span<const std::uint8_t> metadata,
                                       bool sync_frame, unsigned duration_ticks) {
    dts::ObjectChunk chunk;
    if (!metadata.empty()) {
        BitReader bits(metadata);
        unsigned index;
        auto error = dts::object_header(bits, index);
        if (error.empty()) error = index ? "invalid_dts_uhd_presentation_index" : chunk.unpack(bits);
        if (!error.empty()) {
            reset();
            return {.error = error};
        }
    }
    return parse_body(chunk, sync_frame, duration_ticks, true, std::nullopt);
}

DtsUhdObjectFrame DtsUhdObjects::parse_body(const dts::ObjectChunk& chunk, bool sync_frame,
                                             unsigned duration_ticks, bool selectable,
                                             std::optional<std::uint32_t> mask) try {
    auto next = std::move(state_);
    if (sync_frame) {
        if (!duration_ticks || duration_ticks > 4096 || duration_ticks % 512)
            return {.error = "unsupported_dts_uhd_object_timing"};
        if (!chunk.count) return {.error = truncated};
        next = std::make_unique<State>();
        next->duration_ticks = duration_ticks;
        next->index_width = width_;
    } else if (!next) {
        return {.error = "dts_uhd_object_sync_required"};
    } else if (duration_ticks != next->duration_ticks) {
        return {.error = "invalid_dts_uhd_object_timing"};
    }

    // Only the first power-of-two update can cause a second chunk parse.
    // A locally valid position can misalign the following sampling points,
    // smoothing code or group. Reserved tail bits are legal in either parse.
    const bool automatic = next->index_width == IndexWidth::automatic;
    std::unique_ptr<State> prior;
    const auto attempt = [&](State& state, Fields& fields) -> DtsUhdObjectFrame {
        try {
            return state.decode(fields, std::span(chunk.ids).first(chunk.count), sync_frame, selectable, mask, selected_,
                                fields.index_width == IndexWidth::automatic ? &prior : nullptr);
        } catch (std::string_view error) {
            // Unsupported syntax is not evidence against a width convention.
            if (error.starts_with("unsupported_")) throw;
            return {.error = error};
        }
    };
    Fields narrow{chunk.body, next->index_width};
    auto result = attempt(*next, narrow);
    if (automatic && narrow.index_width != IndexWidth::automatic) {
        if (sync_frame) {
            prior = std::make_unique<State>();
            prior->duration_ticks = duration_ticks;
        }
        Fields wide{chunk.body, IndexWidth::count};
        auto other = attempt(*prior, wide);
        if (result && other) return {.error = "unsupported_dts_uhd_source_index_width"};
        if (other) {
            next = std::move(prior);
            result = std::move(other);
        }
    }
    if (result) state_ = std::move(next);
    return result;
} catch (std::string_view error) {
    return {.error = error};
}

} // namespace ooa
