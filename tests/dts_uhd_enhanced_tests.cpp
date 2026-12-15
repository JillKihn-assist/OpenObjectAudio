// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>

#include "fixtures/dts_uhd_enhanced.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace dts_uhd_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

void sequence(Enhanced kind) {
    const bool spread = kind == Enhanced::width || kind == Enhanced::arc;
    const auto bytes = enhanced(kind);
    std::span<const std::uint8_t> remaining(bytes);
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    for (unsigned au = 0; au < 3; ++au) {
        const auto packet = probe.probe_frame(remaining, true);
        CHECK(packet.status == DtsProbeStatus::frame_ready);
        const auto result = decoder.decode(packet.frame, 1, 1024 * au);
        CHECK(result && result.waveform_count == 1);
        const auto& sources = result.metadata.sources;
        const auto& elements = result.frame->data().elements;
        CHECK(sources.size() == (kind == Enhanced::multi ? 3u : 1u) && elements.size() == sources.size());
        for (unsigned slot = 0; slot < sources.size(); ++slot) {
            const auto& source = sources[slot];
            CHECK(source.source_index == slot && source.controls && source.points.size() == 2);
            const auto& raw = *source.controls;
            CHECK(raw.arc_cap == (kind == Enhanced::arc) && !raw.screen_linked);
            CHECK(raw.snap_angle == (spread ? 0u : 72u) && raw.excluded_mask == (spread ? 0u : 1u));
            const auto e = std::ranges::find(elements, ElementId{1793 + slot}, &SceneElement::id);
            CHECK(e != elements.end() && e->point_controls);
            const auto& controls = *e->point_controls;
            CHECK(controls.snap_angle == raw.snap_angle && controls.arc_cap == raw.arc_cap);
            if (spread) CHECK(controls.excluded.empty());
            else CHECK(controls.excluded.size() == 1 && controls.excluded[0].role == SpeakerRole::centre);
            const auto& object = std::get<MonoObject>(e->content);
            CHECK(object.signal == SignalId{769});
            std::size_t spans = 0;
            for (unsigned i = 0; i < 2; ++i) {
                const unsigned tick = au * 2 + i;
                const auto& point = source.points[i];
                constexpr int single[]{-6, -18, -18, 6, 18, 18};
                constexpr int multi[][3]{{-6, 6, 105}, {-105, 6, -6}};
                const int angle = spread ? 0 : kind == Enhanced::multi ? multi[tick == 3][slot] : single[tick];
                CHECK(point.azimuth_degrees == angle && point.radius_aux == 1.0);
                const auto sample = 512 * tick;
                const auto state = sample_physical(std::get<PhysicalRamp>(motion_at(object, sample)), sample);
                const auto polar = to_polar(state.position);
                CHECK(polar && std::abs(polar->azimuth + angle) < 1e-10);

                constexpr unsigned angles[][2]{{}, {18, 24}, {18, 24}, {90, 60}, {360, 180}, {}};
                const auto& pair = angles[spread ? tick : 0];
                CHECK(point.spread_one == pair[0] && point.spread_two == pair[1]);
                if (pair[0] || pair[1]) {
                    const auto& span = controls.spreads.at(spans++);
                    CHECK(span.begin == i * 512 && span.end == span.begin + 512);
                    CHECK(span.first == pair[0] && span.second == pair[1]);
                }
            }
            CHECK(controls.spreads.size() == spans);
            CHECK(e->layout_mixes.size() == (kind == Enhanced::rem ? 2u : 0u));
            for (const auto& mix : e->layout_mixes) {
                // Retain both sends. The renderer suppresses C on this bus.
                CHECK(mix.terms.size() == 2 && mix.layout.size() == 5);
                CHECK(mix.terms[0].output == 0 && mix.terms[0].gain == 23170.0 / 32768);
                CHECK(mix.terms[1].output == 1 && mix.terms[1].gain == -23170.0 / 32768);
            }
        }
        remaining = remaining.subspan(packet.consumed_bytes);
        decoder = decoder.clone(1);
    }
    CHECK(remaining.empty());
}

void finish(Bits& md) {
    md.put(2, 3); md.put(5, 0); md.put(1, 0); // Lambda 0 and no extension.
}

DtsUhdSceneResult bind(Bits md) {
    const auto bytes = enhanced_data::packet(std::move(md), 0);
    const auto packet = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
    CHECK(packet.status == DtsProbeStatus::frame_ready);
    return DtsUhdSceneDecoder{}.decode(packet.frame, 1, 0);
}

void masks() {
    // 0, 12, 16 and 20 raw bits. The last two pairs use the same roles
    // at different elevations. Snap code 31 saturates at a full sphere.
    struct Case { unsigned code, angle, mask, elevation; };
    for (const Case c : {Case{0, 0, 0, 0}, {1, 12, 1, 0}, {30, 360, 0x8000, 45}, {31, 360, 0x80000, 60}}) {
        auto md = enhanced_data::definition(Enhanced::snap, c.code, c.mask);
        md.put(7, 0); // Default coordinates, hold at the second tick.
        finish(md);
        const auto scene = bind(std::move(md));
        CHECK(scene && scene.metadata.sources.at(0).controls.value().excluded_mask == c.mask);
        const auto& controls = scene.frame->data().elements.at(0).point_controls.value();
        CHECK(controls.snap_angle == c.angle);
        if (c.elevation) {
            CHECK(controls.excluded.size() == 2);
            CHECK(controls.excluded[0].role == SpeakerRole::top_rear_left);
            CHECK(controls.excluded[1].role == SpeakerRole::top_rear_right);
            for (const auto& speaker : controls.excluded) CHECK(speaker.position.value().elevation == c.elevation);
        }
    }
}

void all_exclusions() {
    // Two height tiers with the same role exclude that role at any
    // elevation. The raw metadata retains both bits and both LFEs.
    auto md = enhanced_data::definition(Enhanced::snap, 30, 0xfffff);
    md.put(7, 0);
    finish(md);
    const auto scene = bind(std::move(md));
    CHECK(scene && scene.metadata.sources.at(0).controls->excluded_mask == 0xfffff);
    const auto& excluded = scene.frame->data().elements.front().point_controls->excluded;
    CHECK(excluded.size() == 26);
    const auto speaker = [&](SpeakerRole role) -> const Speaker& {
        const auto it = std::ranges::find(excluded, role, &Speaker::role);
        CHECK(it != excluded.end());
        return *it;
    };
    CHECK(!speaker(SpeakerRole::top_front_left).position && !speaker(SpeakerRole::top_rear_right).position);
    CHECK(speaker(SpeakerRole::top_rear_centre).position->azimuth == 180);
    CHECK(speaker(SpeakerRole::bottom_front_centre).position->elevation == -30);
    CHECK(speaker(SpeakerRole::bottom_front_left).position->azimuth == 45);
    CHECK(speaker(SpeakerRole::bottom_front_right).position->azimuth == -45);
}

void geometry_stream(GeometryCase kind) {
    constexpr int azimuth[]{-30, 30, 30, 60, 0, 0, -120, 0};
    constexpr int elevation[]{0, 0, 0, 0, 30, 12, 0, 0};
    constexpr double radius[]{0, .5, .5, 1, 2, .5, 5, 1};
    constexpr double aux[]{0, .5, .5, 1, 2, 2, 1, 1};
    const bool screen = kind == GeometryCase::screen;
    const auto bytes = geometry(kind);
    std::span<const std::uint8_t> remaining(bytes);
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    for (unsigned au = 0; au < 4; ++au) {
        const auto packet = probe.probe_frame(remaining, true);
        CHECK(packet.status == DtsProbeStatus::frame_ready);
        const auto result = decoder.decode(packet.frame, 1, 1024 * au);
        CHECK(result && result.frame->data().elements.size() == 1);
        const auto& source = result.metadata.sources.at(0);
        const auto& element = result.frame->data().elements[0];
        CHECK(source.controls.value().screen_linked == screen);
        CHECK(element.point_geometry && element.point_controls);
        const auto& spatial = *element.point_geometry;
        CHECK(spatial.screen.has_value() == screen);
        if (screen) CHECK(spatial.screen->width_azimuth == 80 && spatial.screen->aspect_ratio == 1.78);
        const auto& spreads = element.point_controls->spreads;
        if (!screen && au == 3) {
            CHECK(spreads.size() == 1 && spreads[0].begin == 0 && spreads[0].end == 512);
            CHECK(spreads[0].first == 60 && spreads[0].second == 30);
        } else CHECK(spreads.empty());
        const auto& object = std::get<MonoObject>(element.content);
        std::size_t spans = 0;
        for (unsigned i = 0; i < 2; ++i) {
            const unsigned t = au * 2 + i;
            const auto& point = source.points.at(i);
            const auto sample = 512 * t;
            const auto state = sample_physical(std::get<PhysicalRamp>(motion_at(object, sample)), sample);
            // Direction survives even at the origin. Distances live in separate spans.
            const auto polar = to_polar(state.position);
            CHECK(polar && std::abs(polar->distance - 1) < 1e-12);
            CHECK(std::abs(polar->azimuth + (screen ? azimuth[t] : -30)) < 1e-10);
            CHECK(std::abs(polar->elevation - (screen ? elevation[t] : 0)) < 1e-10);
            if (screen) continue;
            CHECK(point.radius == radius[t] && point.radius_aux == aux[t]);
            if (radius[t] == 1 && aux[t] == 1) continue;
            const auto& interval = spatial.radii.at(spans++);
            CHECK(interval.begin == i * 512 && interval.end == (i + 1) * 512);
            CHECK(interval.radius == radius[t] && interval.radius_aux == aux[t]);
        }
        CHECK(spatial.radii.size() == spans);
        remaining = remaining.subspan(packet.consumed_bytes);
        decoder = decoder.clone(1);
    }
    CHECK(remaining.empty());
}

void boundaries() {
    auto mask = enhanced_data::definition(Enhanced::snap, 31, 0x80000);
    mask.data.resize(mask.data.size() - 2); // Partial 20-bit exclusion mask.
    auto spread = enhanced_data::definition(Enhanced::width, 0, 0);
    spread.put(5, 0); spread.put(2, 3); // Missing second angle.
    for (const auto* cut : {&mask, &spread})
        CHECK(DtsUhdObjects{}.parse(cut->data, true, 1024).error == "short_dts_uhd_object_metadata");

    auto screen = enhanced_data::definition(Enhanced::snap, 0, 0, true);
    screen.put(7, 0); finish(screen);
    const auto linked = bind(screen);
    CHECK(linked && linked.metadata.sources.at(0).controls.value().screen_linked);
    const auto& reference = linked.frame->data().elements.at(0).point_geometry.value().screen.value();
    CHECK(reference.width_azimuth == 50 && reference.aspect_ratio == 2.39);

    // A separately coded radius uses both the linear and quadratic ranges.
    auto radial = enhanced_data::definition(Enhanced::width, 0, 0);
    radial.put(3, 0); radial.put(2, 3); radial.put(6, 16); radial.put(2, 0);
    radial.put(2, 3); radial.put(6, 40);
    finish(radial);
    const auto aux = bind(radial);
    CHECK(aux);
    const auto& ranges = aux.frame->data().elements.at(0).point_geometry.value().radii;
    CHECK(ranges.size() == 2 && ranges[0].radius == 1 && ranges[1].radius == 1);
    CHECK(ranges[0].radius_aux == 0.5 && ranges[1].radius_aux == 2);

    auto follow = enhanced_data::definition(Enhanced::width, 0, 0);
    follow.put(2, 3); follow.put(6, 16); follow.put(5, 0);
    follow.put(2, 3); follow.put(6, 40);
    finish(follow);
    const auto inherited = bind(follow);
    CHECK(inherited);
    const auto& same = inherited.frame->data().elements.at(0).point_geometry.value().radii;
    CHECK(same.size() == 2 && same[0].radius == 0.5 && same[0].radius_aux == 0.5);
    CHECK(same[1].radius == 2 && same[1].radius_aux == 2);
}
} // namespace

int main() try {
    masks();
    all_exclusions();
    boundaries();
    geometry_stream(GeometryCase::screen);
    geometry_stream(GeometryCase::radial);
    for (auto mode : {Enhanced::snap, Enhanced::multi, Enhanced::width, Enhanced::arc, Enhanced::rem})
        sequence(mode);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
