// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_objects.hpp>

#include "uhd_fields.hpp"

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
constexpr unsigned group_start = 224;

struct Fields {
    BitReader bits;

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw truncated;
        return static_cast<unsigned>(value);
    }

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
    if (!code) return 0.0;
    if (code == 54) return 23170.0 / 32768;
    const double db = code <= 15 ? 2.0 * code - 60 : code <= 30 ? code - 45.0 : 0.5 * code - 30;
    return std::round(32768 * std::pow(10.0, db / 20)) / 32768;
}

struct Source {
    bool radius{}, azimuth{}, elevation{};
    DtsUhdPoint point;

    // §7.8.11.28. Angles are signed Q1 degrees on a 1.5-degree grid.
    void position(Fields& f, bool first) {
        if (const auto r = f.update(first, radius, 6)) {
            const double distance = (*r - 32.0) / 8;
            point.radius = *r <= 32 ? *r / 32.0 : 1 + distance * distance;
        }
        if (const auto a = f.update(first, azimuth, 8, false)) {
            int q1 = std::min(357, 3 * static_cast<int>(*a) - 360);
            if (q1 == 219 || q1 == -219) q1 += q1 > 0 ? 1 : -1;
            point.azimuth_degrees = 0.5 * q1;
        }
        if (const auto e = f.update(first, elevation, 7))
            point.elevation_degrees = 0.5 * std::min(180, 3 * static_cast<int>(*e) - 180);
    }
};

struct Object {
    bool fixed{}, active{}, multipoint{}, gain_present{}, smoothing_present{};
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
            if (type == 17 || type > 19) throw "unsupported_dts_uhd_object_type"sv;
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
            for (auto& source : sources) source.position(f, first);
            return;
        }
        const auto count = f.variable({2, 3, 4, 5}) + 1;
        // Table 7-32 names the width helper without defining its boundary
        // convention. Decode only when count and last index need equal bits.
        const unsigned width = std::bit_width(count);
        if (width != std::bit_width(count - 1)) throw "unsupported_dts_uhd_source_index_width"sv;
        if (first) sources.resize(count);
        else if (count != sources.size()) throw "unsupported_dts_uhd_source_count_change"sv;
        std::bitset<60> seen; // 4 + 8 + 16 + 32 possible count codes.
        for (unsigned i = 0; i < count; ++i) {
            const unsigned index = f.read(width);
            if (index >= count || seen.test(index)) throw "invalid_dts_uhd_source_index"sv;
            seen.set(index);
            sources[index].position(f, first);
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

} // namespace

struct DtsUhdObjects::State {
    unsigned duration_ticks{};
    std::array<Object, group_start> objects{};

    DtsUhdObjectFrame decode(Fields f, bool sync) {
        DtsUhdObjectFrame result{.duration_ticks = duration_ticks};
        std::bitset<group_start> seen;
        const bool has_chunk = f.bits.remaining_bits() != 0;
        if (sync || has_chunk) {
            // §§6.3.2–5. Only IDs with metadata in this frame are listed.
            if (f.read(8) != 1) throw "unsupported_dts_uhd_metadata_chunk"sv;
            if (f.variable({0, 2, 4, 4})) throw "invalid_dts_uhd_presentation_index"sv;
            const auto count = f.variable({3, 4, 6, 8}) + 1;
            if (count > 256) throw "invalid_dts_uhd_object_count"sv;
            if (count > group_start) throw "unsupported_dts_uhd_object_group"sv;
            std::array<unsigned, group_start> ids;
            for (unsigned i = 0; i < count; ++i) {
                const auto id = f.read(f.read(1) ? 8 : 4);
                if (id >= group_start) throw "unsupported_dts_uhd_object_group"sv;
                if (seen.test(id) || objects[id].fixed) throw "duplicate_dts_uhd_object"sv;
                seen.set(id);
                ids[i] = id;
            }
            if (sync) {
                // §§7.4–5, 7.8.2. A selectable presentation carries four
                // layout scale flags, then distributed and studio metadata.
                if (f.read(4)) throw "unsupported_dts_uhd_presentation_scale"sv;
                if (f.read(1)) throw "unsupported_dts_uhd_distributed_metadata"sv;
                if (f.read(1)) throw "unsupported_dts_uhd_studio_metadata"sv;
            }
            for (unsigned i = 0; i < count; ++i) objects[ids[i]].append(ids[i], f, false, result);
            // §6.3.7 permits reserved fields before the chunk boundary.
        }
        for (unsigned id = 0; id < objects.size(); ++id) {
            auto& object = objects[id];
            if (seen.test(id) || object.sources.empty()) continue;
            if (object.fixed) object.append(id, f, true, result);
            else if (has_chunk) object = {}; // Table 7-16: deregister missing dynamic IDs.
            else throw "missing_dts_uhd_object_metadata"sv;
        }
        return result;
    }
};

DtsUhdObjects::DtsUhdObjects() = default;
DtsUhdObjects::DtsUhdObjects(const DtsUhdObjects& other)
    : state_(other.state_ ? std::make_unique<State>(*other.state_) : nullptr) {}
DtsUhdObjects::~DtsUhdObjects() = default;
DtsUhdObjects::DtsUhdObjects(DtsUhdObjects&&) noexcept = default;
DtsUhdObjects& DtsUhdObjects::operator=(DtsUhdObjects&&) noexcept = default;

void DtsUhdObjects::reset() noexcept { state_.reset(); }

DtsUhdObjectFrame DtsUhdObjects::parse(std::span<const std::uint8_t> metadata,
                                       bool sync_frame, unsigned duration_ticks) try {
    auto next = std::move(state_);
    if (sync_frame) {
        if (!duration_ticks || duration_ticks > 4096 || duration_ticks % 512)
            return {.error = "unsupported_dts_uhd_object_timing"};
        next = std::make_unique<State>();
        next->duration_ticks = duration_ticks;
    } else if (!next) {
        return {.error = "dts_uhd_object_sync_required"};
    } else if (duration_ticks != next->duration_ticks) {
        return {.error = "invalid_dts_uhd_object_timing"};
    }
    auto result = next->decode(Fields{BitReader(metadata)}, sync_frame);
    state_ = std::move(next);
    return result;
} catch (std::string_view error) {
    return {.error = error};
}

} // namespace ooa
