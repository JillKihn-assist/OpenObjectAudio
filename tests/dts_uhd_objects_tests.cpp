// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_objects.hpp>

#include "fixtures/dts_uhd_object_stream.hpp"

#include <bit>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

using dts_fixture::Bits;
using dts_fixture::Bytes;
using ooa::DtsUhdObjects;
using uhd_fixture::variable;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check(static_cast<bool>(expression), #expression, __LINE__)

Bits header(bool sync, std::initializer_list<unsigned> ids) {
    Bits b;
    b.put(8, 1);
    b.put(1, 0);
    variable(b, static_cast<unsigned>(ids.size() - 1), {3, 4, 6, 8});
    for (const auto id : ids) {
        b.put(1, id > 15);
        b.put(id > 15 ? 8 : 4, id);
    }
    if (sync) b.put(6, 0);
    return b;
}

void begin_object(Bits& b, unsigned chunk, unsigned wave, bool fixed, unsigned representation,
                  unsigned descriptor, unsigned importance = 7) {
    b.put(1, 1); b.put(1, fixed); b.put(1, 1);
    b.put(3, representation); b.put(3, importance); b.put(1, descriptor != 0);
    if (descriptor) {
        b.put(1, descriptor < 8);
        b.put(descriptor < 8 ? 3 : 5, descriptor);
    }
    variable(b, chunk, {1, 4, 4, 8});
    variable(b, wave, {3, 3, 4, 8});
}

void source(Bits& b, unsigned chunk, unsigned wave, bool fixed = false, unsigned type = 6,
            bool composite = false) {
    begin_object(b, chunk, wave, fixed, type, composite ? 17 : 0);
    b.put(2, 0); // No loudness or interaction.
    if (type == 6) b.put(2, 0); // One waveform, implicit for type 7.
    b.put(2, 0); // Basic renderer.
}

void object_properties() {
    // TS 103 491 §5.2.2.3. Walk the grid in quarter-dB steps, starting at -61 dB.
    constexpr unsigned runs[][2]{{1, 0}, {5, 12}, {3, 8}, {10, 4}, {6, 2},
                                 {24, 1}, {4, 2}, {6, 4}, {2, 8}, {3, 12}};
    constexpr unsigned boost[]{0, 3, 6, 12};
    constexpr unsigned attenuation[]{0, 3, 6, 9, 12, 20, 30, 200};
    constexpr unsigned angle[]{0, 15, 30, 45, 60, 90, 120, 180};
    DtsUhdObjects decoder;
    double level = -61;
    unsigned code = 0;
    for (const auto& [count, step] : runs) {
        for (unsigned i = 0; i < count; ++i, ++code) {
            level += 0.25 * step;
            auto md = header(true, {223});
            begin_object(md, 255, 30, false, 6, 3, 5);
            md.put(1, 1); md.put(6, code); md.put(2, code & 3);
            md.put(2, 3); // Interactive with explicit limits.
            md.put(2, code & 3); md.put(3, code & 7);
            md.put(3, code >> 3); md.put(3, 7 - (code & 7));
            variable(md, 1, {1, 3, 3, 4}); // Two waveforms, one object.
            md.put(2, 0); md.put(2, 3); md.put(6, 54); // Basic renderer and authored gain.
            for (auto azimuth : {100u, 140u}) {
                md.put(2, 1); md.put(8, azimuth); md.put(1, 0);
            }
            md.put(2, 3); md.put(5, 25); md.put(1, 0);
            const auto frame = decoder.parse(md.data, true, 512, true);
            CHECK(frame && frame.properties.size() == 1 && frame.sources.size() == 2);
            const auto& p = frame.properties.front();
            CHECK(p.object_id == 223 && p.presentation_index == 0 && p.object_type == 3 && p.importance == 5);
            CHECK((p.loudness == ooa::DtsUhdLoudness{code, level, bool(code & 2), bool(code & 1)}));
            CHECK((p.interaction == ooa::DtsUhdInteraction{true, boost[code & 3], attenuation[code & 7],
                                                          angle[code >> 3], angle[7 - (code & 7)]}));
            for (unsigned n : {0u, 1u}) {
                const auto& s = frame.sources[n];
                CHECK(s.object_id == 223 && s.audio_chunk_index == 255 && s.waveform_index == 30 + n);
                CHECK(s.smoothing_code == 25 && s.points[0].azimuth_degrees == (n ? 30 : -30));
                CHECK(s.points[0].gain == 23170.0 / 32768);
            }
            if (!code) {
                for (std::size_t n = 0; n < md.data.size(); ++n) {
                    auto branch = decoder;
                    const auto cut = branch.parse(std::span(md.data).first(n), true, 512, true);
                    CHECK(!cut && cut.properties.empty() && cut.sources.empty());
                    CHECK(branch.parse({}, false, 512).error == "dts_uhd_object_sync_required");
                }
            }
        }
    }
    auto hold = header(false, {223});
    hold.put(5, 0b10000); // Inactive, hold points and smoothing.
    const auto inactive = decoder.parse(hold.data, false, 512);
    CHECK(inactive && inactive.sources.size() == 2 && !inactive.sources.front().active && inactive.properties.size() == 1);
    CHECK((inactive.properties.front().loudness == ooa::DtsUhdLoudness{63, 0, true, true}));
    CHECK((inactive.properties.front().interaction == ooa::DtsUhdInteraction{true, 12, 200, 180, 0}));
}

void property_lifetime() {
    DtsUhdObjects decoder;
    auto first = header(true, {11, 15, 224});
    for (auto representation : {0u, 4u}) {
        begin_object(first, 3, representation, true, representation, 19);
        first.put(1, 1); first.put(6, 48); first.put(2, 2);
        first.put(2, 3); first.put(2, 2); first.put(3, 5); // No angle indices on beds or HOA.
        if (representation == 0) first.put(4, 1); // Stereo bed.
        else {
            first.put(2, 0); first.put(3, 4); first.put(1, 0); // Mono HOA, no REM.
        }
        first.put(2, 0); // Unity gain, no extension.
    }
    first.put(2, 3); first.put(2, 1); // Fixed active group with two members.
    first.put(5, 11); first.put(5, 15); first.put(2, 1); first.put(1, 0);
    const auto initial = decoder.parse(first.data, true, 512, true);
    CHECK(initial && initial.groups.size() == 1 && initial.properties.size() == 2);
    CHECK(initial.beds.size() == 1 && initial.beds[0].active && initial.beds[0].channel_mask == 2);
    CHECK(initial.hoa.size() == 1 && !initial.hoa[0].active && initial.hoa[0].adapter == 4);
    for (const auto& p : initial.properties) {
        CHECK(p.object_type == 19 && p.importance == 7);
        CHECK((p.loudness == ooa::DtsUhdLoudness{48, -21, true, false}));
        CHECK((p.interaction == ooa::DtsUhdInteraction{true, 6, 20, 0, 0}));
    }
    CHECK(decoder.parse({}, false, 512).properties == initial.properties);

    // The checkpoint still knows the sync-frame limits flag when a new ID joins.
    auto checkpoint = decoder;
    auto late = header(false, {7});
    begin_object(late, 3, 2, false, 7, 0);
    late.put(3, 0b011); late.put(2, 3); late.put(3, 7); late.put(3, 4); late.put(3, 6);
    late.put(3, 0); late.put(3, 2); // Basic renderer, unity gain, three indexed positions.
    for (unsigned i = 0; i < 3; ++i) {
        late.put(2, i); late.put(2, 1); late.put(8, 100 + 20 * i); late.put(1, 0);
    }
    late.put(2, 0);
    const auto added = checkpoint.parse(late.data, false, 512);
    CHECK(added && added.sources.size() == 3 && added.sources[2].points[0].azimuth_degrees == 30);
    CHECK(added.properties.size() == 3 && added.properties[0].object_id == 7);
    CHECK(!added.properties[0].loudness && added.properties[0].object_type == 0);
    CHECK((added.properties[0].interaction == ooa::DtsUhdInteraction{true, 12, 200, 60, 120}));
    CHECK(added.properties[1] == initial.properties[0] && added.properties[2] == initial.properties[1]);
    CHECK(decoder.parse({}, false, 512).properties == initial.properties);

    // Retire ID 7 and reuse it with a new definition. A later sync can also
    // clear the FTOC flag, removing the per-object limits bit altogether.
    auto retired = header(false, {9});
    source(retired, 3, 2); retired.put(6, 0);
    const auto replacement = checkpoint.parse(retired.data, false, 512);
    CHECK(replacement && replacement.properties.size() == 3 && replacement.properties[0].object_id == 9);
    CHECK(!replacement.properties[0].loudness && !replacement.properties[0].interaction);
    for (bool sync : {false, true}) {
        auto preset = header(sync, {7});
        begin_object(preset, 3, 2, false, 6, 0);
        preset.put(2, 1); // Interactive without loudness.
        if (!sync) preset.put(1, 0);
        preset.put(4, 0); preset.put(3, 1); preset.put(8, 140); preset.put(3, 0);
        const auto restored = checkpoint.parse(preset.data, sync, 512);
        CHECK(restored && restored.properties.size() == (sync ? 1u : 3u));
        CHECK((restored.properties[0].interaction == ooa::DtsUhdInteraction{false, 6, 0, 0, 0}));
        CHECK(restored.sources[0].points[0].azimuth_degrees == 30);
    }
}

void navigation_and_motion() {
    DtsUhdObjects decoder;
    const auto first = decoder.parse(dts_uhd_fixture::metadata(1024), true, 1024);
    CHECK(first && first.duration_ticks == 1024 && first.sources.size() == 2);
    const auto& a = first.sources[0];
    const auto& b = first.sources[1];
    CHECK(a.object_id == 7 && a.source_index == 0 && a.audio_chunk_index == 3 && a.waveform_index == 1);
    CHECK(b.object_id == 11 && b.source_index == 0 && b.audio_chunk_index == 3 && b.waveform_index == 0);
    CHECK(a.active && b.active && a.smoothing_code == 0 && b.smoothing_code == 0);
    CHECK(a.points.size() == 2 && b.points.size() == 2);
    CHECK(a.points[0].tick_offset == 0 && a.points[0].azimuth_degrees == -30);
    CHECK(a.points[1].tick_offset == 512 && a.points[1].azimuth_degrees == 30);
    CHECK(b.points[0].azimuth_degrees == 30 && b.points[1].azimuth_degrees == -30);
    CHECK(a.points[1].gain == 1 && b.points[1].gain == 23170.0 / 32768);

    // Reverse the metadata order. Inactive 11 holds then moves. 7 holds
    // its final point and gets a new per-object smoothing coefficient.
    auto next = header(false, {11, 7});
    next.put(6, 0b100101); next.put(8, 47); next.put(2, 0);
    next.put(5, 0b11001); next.put(5, 31); next.put(1, 0);
    const auto second = decoder.parse(next.data, false, 1024);
    CHECK(second && second.sources.size() == 2);
    const auto& x = second.sources[0];
    const auto& y = second.sources[1];
    CHECK(!x.active && x.object_id == 11 && x.waveform_index == 0 && x.smoothing_code == 0);
    CHECK(x.points[0].azimuth_degrees == -30 && x.points[1].azimuth_degrees == -110);
    CHECK(y.active && y.object_id == 7 && y.waveform_index == 1 && y.smoothing_code == 31);
    CHECK(y.points[0].azimuth_degrees == 30 && y.points[1].azimuth_degrees == 30);
    CHECK(a.smoothing_code == 0 && a.points[0].azimuth_degrees == -30); // Owned first frame.
}

void multiple_sources() {
    // Independently packed type 6, ID 9, two sources. Only the first
    // source changes its azimuth at tick 512. Radius/elevation are held.
    const Bytes md{1, 2, 0x40, 0xbb, 0xa1, 1, 0x1a, 0x16, 0x4e, 0xd0, 0xb1, 0x8c, 0};
    DtsUhdObjects decoder;
    const auto result = decoder.parse(md, true, 1024);
    CHECK(result && result.sources.size() == 2);
    const auto& a = result.sources[0];
    const auto& b = result.sources[1];
    CHECK(a.object_id == 9 && b.object_id == 9 && a.source_index == 0 && b.source_index == 1);
    CHECK(a.waveform_index == 0 && b.waveform_index == 1);
    CHECK(a.points[0].azimuth_degrees == -30 && a.points[1].azimuth_degrees == 30);
    CHECK(a.points[1].elevation_degrees == 45 && a.points[1].radius == 0.5);
    CHECK(b.points[1].radius == 1 && b.points[1].azimuth_degrees == 0 && b.points[1].elevation_degrees == 0);
}

void indexed_sources() {
    DtsUhdObjects decoder;
    for (unsigned count = 1; count <= 60; ++count) {
        auto md = header(true, {7});
        source(md, 3, 31, false, 7);
        md.put(1, 0); // Unity gain.
        variable(md, count - 1, {2, 3, 4, 5});
        const auto width = std::bit_width(count - 1);
        // Index in descending order, each source with a distinct azimuth.
        for (unsigned i = count; i-- > 0;) {
            md.put(width, i);
            // A single point consumes zero index bits here. Its radius
            // presence flag would give an out-of-range one-bit index.
            if (count == 1) md.put(2, 2);
            else md.put(1, 0);
            md.put(1, 1); md.put(8, 120 + i); md.put(1, 0);
        }
        md.put(1, 1); // Next tick updates only the first source, in ascending order.
        variable(md, count - 1, {2, 3, 4, 5});
        for (unsigned i = 0; i < count; ++i) {
            md.put(width, i);
            if (count == 1) md.put(1, 0);
            md.put(1, i == 0);
            if (i == 0) md.put(8, 100);
        }
        md.put(2, 3); md.put(5, 0); md.put(1, 0);
        const auto parsed = decoder.parse(md.data, true, 1024);
        CHECK(parsed && parsed.sources.size() == count);
        for (unsigned i = 0; i < count; ++i) {
            const auto& point = parsed.sources[i];
            CHECK(point.waveform_index == 31 && point.source_index == i);
            CHECK(point.points.size() == 2 && point.points[0].azimuth_degrees == 1.5 * i);
            CHECK(point.points[1].azimuth_degrees == (i ? 1.5 * i : -30.0));
        }
    }
}

void point_registration() {
    using Width = ooa::DtsUhdIndexWidth;
    using Rule = ooa::DtsUhdNewPoints;
    // Register one new point at a time. Putting it first on the wire
    // also checks that existing presence flags stay at their indices.
    for (auto width : {Width::last_index, Width::count}) {
        for (auto rule : {Rule::object_defaults, Rule::point_start}) {
            DtsUhdObjects reader({}, width, rule);
            for (unsigned n = 1; n <= 60; ++n) {
                auto md = header(n == 1, {7});
                if (n == 1) {
                    source(md, 3, 1, false, 7);
                    md.put(1, 0); // Unity gain for the object's lifetime.
                } else md.put(3, 7); // Active, update positions.
                variable(md, n - 1, {2, 3, 4, 5});
                const auto bits = std::bit_width(width == Width::count ? n : n - 1);
                for (unsigned i = n; i-- > 0;) {
                    md.put(bits, i);
                    if (i && rule == Rule::object_defaults) continue;
                    if (i == n - 1) {
                        md.put(2, 1); md.put(8, 100 + i); md.put(1, 0);
                    } else md.put(1, 0); // Hold azimuth.
                }
                if (n == 1) { md.put(2, 3); md.put(5, 22); }
                else md.put(1, 0);
                md.put(1, 0);
                const auto frame = reader.parse(md.data, n == 1, 512);
                CHECK(frame && frame.sources.size() == n);
                for (unsigned i = 0; i < n; ++i) {
                    const auto& s = frame.sources[i];
                    CHECK(s.source_index == i && s.waveform_index == 1 && s.smoothing_code == 22);
                    CHECK(s.points.size() == 1 && s.points.front().active);
                    const auto angle = i && rule == Rule::object_defaults ? 0.0 : 1.5 * i - 30.0;
                    CHECK(s.points[0].azimuth_degrees == angle && s.points[0].radius == 1.0);
                }
            }
        }
    }

    // Composite points need a type tag. Only the explicit point-start
    // convention can signal a new direct sound in a later update.
    auto sync = header(true, {7});
    source(sync, 3, 0, false, 7, true);
    sync.put(1, 0); sync.put(3, 0); // Unity gain, one point, zero index bits.
    sync.put(6, 0); // Direct, default position.
    sync.put(2, 3); sync.put(5, 0); sync.put(1, 0);
    auto next = header(false, {7});
    next.put(3, 7); next.put(3, 2);
    next.put(2, 1); next.put(3, 0); next.put(2, 1); next.put(8, 140); next.put(1, 0);
    next.put(2, 0); // Returning slot 0 has no position bits.
    next.put(2, 2);
    DtsUhdObjects defaults({}, Width::last_index, Rule::object_defaults);
    CHECK(defaults.parse(sync.data, true, 512));
    CHECK(defaults.parse(next.data, false, 512).error == "unsupported_dts_uhd_renderer_source");
    DtsUhdObjects points({}, Width::last_index, Rule::point_start);
    CHECK(points.parse(sync.data, true, 512));
    auto branch = points;
    auto reflection = next;
    reflection.put(3, 1); reflection.put(5, 0);
    CHECK(branch.parse(reflection.data, false, 512).error == "unsupported_dts_uhd_renderer_source");
    CHECK(!branch.parse(next.data, false, 512));
    next.put(3, 0); next.put(2, 1); next.put(8, 100); next.put(1, 0);
    next.put(2, 0); // Hold lambda, no extension.
    const auto regular = points.parse(next.data, false, 512);
    CHECK(regular && regular.sources.size() == 3);
    CHECK(regular.sources[1].points[0].azimuth_degrees == 30);
    CHECK(regular.sources[2].points[0].azimuth_degrees == -30);
}

void width_evidence() {
    using Width = ooa::DtsUhdIndexWidth;
    DtsUhdObjects decoder;
    const auto indexed = [](unsigned count) {
        auto md = header(true, {7});
        source(md, 3, 1, false, 7);
        md.put(1, 0);
        variable(md, count - 1, {2, 3, 4, 5});
        return md;
    };
    // The same 18 bits end exactly at the smoothing flag either way.
    // One-bit indices give elevation -78° on slot 1. Two-bit indices
    // give azimuth -27° on slot 0. Neither interpretation can be chosen.
    auto ambiguous = indexed(2);
    ambiguous.put(18, 0b000101100110001000);
    ambiguous.put(2, 0);

    // Both readings of the first position are valid. With a zero-bit
    // index the lambda's presence bit instead opens a truncated extension.
    auto wide = indexed(1);
    wide.put(4, 0);
    wide.put(2, 3); wide.put(5, 18); wide.put(1, 0);
    const auto inferred = decoder.parse(wide.data, true, 512);
    CHECK(inferred && inferred.index_width == Width::count);
    CHECK(inferred.sources[0].smoothing_code == 18);
    DtsUhdObjects forced({}, Width::last_index);
    CHECK(forced.parse(wide.data, true, 512).error == "short_dts_uhd_object_metadata");

    // The inverse case. The first reserved bit follows an empty extension
    // flag in the shorter reading. In the longer reading it starts an
    // extension whose length cannot be read.
    auto narrow = indexed(1);
    narrow.put(6, 1);
    const auto other = decoder.parse(narrow.data, true, 512);
    CHECK(other && other.index_width == Width::last_index && !other.sources[0].smoothing_code);

    // A predictive update can supply the first width evidence. It must
    // retain the three previous positions and commit only the winning branch.
    auto start = indexed(3);
    for (unsigned i = 0; i < 3; ++i) {
        start.put(2, i); start.put(2, 1); start.put(8, 100 + i * 20); start.put(1, 0);
    }
    start.put(2, 3); start.put(5, 6); start.put(1, 0);
    CHECK(decoder.parse(start.data, true, 512).index_width == Width::automatic);
    auto before = decoder;
    auto update = header(false, {7});
    update.put(3, 7); update.put(3, 0); // Update one slot.
    update.put(1, 1); update.put(1, 0); // Slot 1, hold azimuth.
    update.put(1, 1); update.put(5, 12); update.put(1, 0);
    update.put(2, 1); // Reserved. A zero-bit index would open an extension here.
    const auto changed = decoder.parse(update.data, false, 512);
    CHECK(changed && changed.index_width == Width::count && changed.sources.size() == 3);
    CHECK(changed.sources[1].smoothing_code == 12);
    for (unsigned i = 0; i < 3; ++i) {
        const auto& p = changed.sources[i].points[0];
        CHECK(p.active == (i == 1) && p.azimuth_degrees == 30.0 * i - 30.0);
    }
    auto alternate = header(false, {7});
    alternate.put(3, 7); alternate.put(3, 0);
    alternate.put(1, 1); alternate.put(8, 101); // Zero-bit index, new azimuth.
    alternate.put(2, 0);
    const auto alt = before.parse(alternate.data, false, 512);
    CHECK(alt && alt.index_width == Width::last_index && alt.sources[0].points[0].azimuth_degrees == -28.5);
    // Descriptor 17. Both widths are syntactically possible, but one
    // places a one in the renderer source type. Lack of support for a
    // reflection must never select the competing direct-sound reading.
    for (unsigned count : {1u, 2u}) {
        auto md = header(true, {7});
        source(md, 3, 1, false, 7, true);
        md.put(1, 0);
        variable(md, count - 1, {2, 3, 4, 5});
        if (count == 1) {
            md.put(3, 0); md.put(2, 2); md.put(2, 0);
        } else {
            for (unsigned i : {1u, 0u}) {
                md.put(2, i); md.put(3, 0); md.put(3, 0);
            }
        }
        md.put(2, 3); md.put(6, 0);
        DtsUhdObjects direct({}, count == 1 ? Width::last_index : Width::count);
        CHECK(direct.parse(md.data, true, 512));
        CHECK(decoder.parse(md.data, true, 512).error == "unsupported_dts_uhd_renderer_source");
        CHECK(decoder.parse({}, false, 512).error == "dts_uhd_object_sync_required");
    }
    for (unsigned count : {2u, 4u, 8u, 16u, 32u}) {
        auto md = indexed(count);
        for (unsigned i = 0; i < count; ++i) {
            // A narrower read sees duplicate slot zero on the second entry.
            md.put(std::bit_width(count), i);
            md.put(3, 0);
        }
        md.put(2, 3); md.put(5, 18); md.put(1, 0);
        const auto first = decoder.parse(md.data, true, 512);
        CHECK(first && first.index_width == Width::count && first.sources.size() == count &&
              first.sources.back().smoothing_code == 18);

        // Slot 1 survives alone. Its single-bit index would be mistaken
        // for a lambda update by the alternative zero-width reader.
        auto next = header(false, {7});
        next.put(3, 7);
        next.put(3, 0);
        next.put(1, 1);
        next.put(2, 0);
        auto copy = decoder;
        const auto held = copy.parse(next.data, false, 512);
        CHECK(held && held.sources.size() == count);
        for (unsigned i = 0; i < count; ++i) {
            CHECK(held.sources[i].source_index == i && held.sources[i].smoothing_code == 18);
            CHECK(held.sources[i].points[0].active == (i == 1));
        }
        // A sync frame must not borrow the earlier width convention.
        const auto both = decoder.parse(ambiguous.data, true, 512);
        CHECK(!both && both.error == "unsupported_dts_uhd_source_index_width" && both.sources.empty());
        CHECK(decoder.parse(next.data, false, 512).error == "dts_uhd_object_sync_required");
    }
}

void composite_sources() {
    DtsUhdObjects decoder;
    for (unsigned type : {6u, 7u}) {
        const unsigned count = type == 6 ? 1 : 3;
        for (unsigned kind = 0; kind < 8; ++kind) {
            auto md = header(true, {7});
            source(md, 3, 1, false, type, true);
            md.put(1, 0);
            if (type == 7) md.put(3, 2);
            for (unsigned i = count; i-- > 0;) {
                if (type == 7) md.put(2, i);
                md.put(3, i == 0 ? kind : 0); // Descriptor 17 source type.
                md.put(2, 1); md.put(8, 100 + 20 * i); md.put(1, 0);
            }
            md.put(1, 1); // Second tick changes position without a source type.
            if (type == 7) md.put(3, 2);
            for (unsigned i = 0; i < count; ++i) {
                if (type == 7) md.put(2, i);
                md.put(1, 1); md.put(8, 140 - 20 * i);
            }
            md.put(2, 3); md.put(5, 0); md.put(1, 0);
            const auto parsed = decoder.parse(md.data, true, 1024);
            if (kind) {
                CHECK(!parsed && parsed.error == "unsupported_dts_uhd_renderer_source");
                continue;
            }
            CHECK(parsed && parsed.sources.size() == count);
            for (unsigned i = 0; i < count; ++i) {
                const auto& slot = parsed.sources[i];
                CHECK(slot.source_index == i && slot.waveform_index == 1);
                CHECK(slot.points[0].azimuth_degrees == 30.0 * i - 30.0);
                CHECK(slot.points[1].azimuth_degrees == 30.0 - 30.0 * i);
            }
        }
    }
}

void quantization() {
    auto md = header(true, {0});
    source(md, 255, 31);
    md.put(2, 2); md.put(2, 2); // Gain and radius present, start at preset values.
    md.put(1, 1); md.put(8, 193); md.put(2, 2); // Immediate azimuth, preset elevation.
    for (unsigned code : {0u, 15u, 25u, 48u, 60u}) {
        md.put(2, 3); md.put(6, code); // Update gain.
        md.put(1, 1); md.put(6, 40);   // Outside the reference sphere.
        md.put(1, 1); md.put(8, 255);
        md.put(1, 1); md.put(7, 127);
    }
    md.put(4, 0); // Hold last two points, preset smoothing, no extension.
    DtsUhdObjects decoder;
    const auto result = decoder.parse(md.data, true, 4096);
    CHECK(result && result.sources.size() == 1);
    const auto& s = result.sources.front();
    CHECK(s.audio_chunk_index == 255 && s.waveform_index == 31 && !s.smoothing_code);
    CHECK(s.points.size() == 8 && s.points[0].azimuth_degrees == 110 && s.points[0].radius == 1);
    CHECK(s.points[1].radius == 2 && s.points[1].azimuth_degrees == 178.5 && s.points[1].elevation_degrees == 90);
    constexpr unsigned gain_q15[]{32768, 0, 1036, 3277, 16423, 32768, 32768, 32768};
    for (unsigned i = 0; i < 8; ++i) {
        CHECK(s.points[i].tick_offset == i * 512);
        CHECK(s.points[i].gain == gain_q15[i] / 32768.0);
    }
}

void lifetime() {
    auto md = header(true, {223, 2});
    source(md, 18, 7, true);
    md.put(6, 1); // Default point and smoothing, followed by an extension.
    md.put(8, 4); md.put(5, 21); // Five uninterpreted bits.
    source(md, 18, 8);
    md.put(6, 0);
    DtsUhdObjects decoder;
    const auto first = decoder.parse(md.data, true, 512);
    CHECK(first && first.sources.size() == 2 && first.sources[1].waveform_index == 8);
    auto replacement = header(false, {1});
    source(replacement, 18, 9);
    replacement.put(6, 0);
    const auto held = decoder.parse(replacement.data, false, 512);
    CHECK(held && held.sources.size() == 2 && held.sources[1].object_id == 223);
    CHECK(held.sources[1].audio_chunk_index == 18 && held.sources[1].waveform_index == 7);
    auto rejoined = header(false, {2});
    source(rejoined, 1, 0);
    rejoined.put(6, 0);
    const auto rebound = decoder.parse(rejoined.data, false, 512);
    CHECK(rebound && rebound.sources.size() == 2 && rebound.sources[0].audio_chunk_index == 1);
    auto redundant = header(false, {223});
    redundant.put(4, 0b1100);
    CHECK(!decoder.parse(redundant.data, false, 512));
    CHECK(!decoder.parse({}, false, 512)); // Error dropped history.
    auto fixed = header(true, {8});
    source(fixed, 3, 0, true);
    fixed.put(6, 0);
    CHECK(decoder.parse(fixed.data, true, 512));
    const auto inherited = decoder.parse({}, false, 512);
    CHECK(inherited && inherited.sources.size() == 1 && inherited.sources[0].object_id == 8);
    CHECK(decoder.parse(dts_uhd_fixture::metadata(512), true, 512).sources.size() == 2);
    CHECK(!decoder.parse({}, false, 512)); // Only all-static frames can omit the chunk.
    CHECK(decoder.parse(fixed.data, true, 512));
    decoder.reset();
    CHECK(!decoder.parse({}, false, 512));
}

void malformed() {
    DtsUhdObjects decoder;
    // ID 9, azimuth -30°, elevation +45°, with no reserved tail bytes.
    const Bytes valid{1, 2, 0x40, 0xbb, 0xa1, 0x10, 0x0b, 0x27, 0x6b, 0};
    for (std::size_t n = 0; n < valid.size(); ++n) {
        const auto result = decoder.parse(std::span(valid).first(n), true, 512);
        CHECK(!result && !result.error.empty() && result.sources.empty());
    }
    CHECK(!decoder.parse(valid, false, 512));
    CHECK(!decoder.parse(valid, true, 480));
    CHECK(decoder.parse(valid, true, 512));
    CHECK(!decoder.parse({}, false, 1024));
    CHECK(!decoder.parse({}, false, 512));
    auto duplicate = header(true, {7, 7});
    source(duplicate, 0, 0); duplicate.put(6, 0);
    source(duplicate, 0, 1); duplicate.put(6, 0);
    CHECK(!decoder.parse(duplicate.data, true, 512));
    const auto single = [&](unsigned id, unsigned chunk, unsigned wave, unsigned type, unsigned gain) {
        auto md = header(true, {id});
        source(md, chunk, wave, false, type);
        md.put(2, 3); md.put(6, gain);
        md.put(5, 0);
        return decoder.parse(md.data, true, 512);
    };
    CHECK(single(7, 3, 0, 6, 60));
    CHECK(!single(224, 3, 0, 6, 60)); // Object group
    CHECK(!single(7, 256, 0, 6, 60));
    CHECK(!single(7, 3, 32, 6, 60));
    CHECK(!single(7, 3, 0, 5, 60)); // Audio tracks with mixing matrix.
    CHECK(!single(7, 3, 0, 6, 61));
    auto extended = header(true, {7});
    source(extended, 3, 0);
    extended.put(6, 1);
    variable(extended, 1023, {7, 9, 11, 13});
    CHECK(!decoder.parse(extended.data, true, 512));
}

} // namespace

int main() try {
    object_properties();
    property_lifetime();
    navigation_and_motion();
    multiple_sources();
    indexed_sources();
    point_registration();
    width_evidence();
    composite_sources();
    quantization();
    lifetime();
    malformed();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
