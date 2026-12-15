// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_point_rem.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace dts_uhd_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr double q = 23170.0 / 32768, p = 16423.0 / 32768;
constexpr double gains[]{1, q, q, p, p, 1};

// Expected coefficients on the original XLL waveforms, before object gain.
std::vector<DtsUhdRem::Term> matrix(bool multi, unsigned tick) {
    const bool reversed = tick == 1 || tick == 2;
    if (multi) {
        if (tick == 3) return {{0, 0, -1}};
        const double left = reversed ? -q : q;
        return {{0, 0, left}, {0, 1, -left}};
    }
    if (tick == 3) return {{0, 0, 1}};
    if (reversed) return {{0, 0, -p}, {0, 1, 1}, {1, 0, 1}, {1, 1, q}};
    return {{0, 0, 1}, {0, 1, -p}, {1, 0, q}, {1, 1, 1}};
}

void check_period(const DtsUhdSceneResult& scene, bool multi, unsigned tick, bool adjusted) {
    using enum SpeakerRole;
    const auto period = tick % 2;
    const auto& sources = scene.metadata.sources;
    const auto& rem = *sources.front().rem->periods.at(period);
    CHECK(!rem.share && rem.matrices.size() == 1);
    const auto& raw = rem.matrices.front();
    const auto roles = multi && tick == 3
        ? std::vector{centre, front_left, front_right, surround_left, surround_right}
        : std::vector{front_left, front_right};
    CHECK(!raw.extend && std::ranges::equal(raw.layout, roles, {}, &Speaker::role));
    const auto expected = matrix(multi, tick);
    CHECK(raw.terms.size() == expected.size());
    for (const auto& term : expected)
        CHECK(std::ranges::any_of(raw.terms, [&](const auto& t) {
            return t.input == term.input && t.output == term.output && t.coefficient == term.coefficient;
        }));

    const auto& elements = scene.frame->data().elements;
    const double factor = adjusted ? 0.5 : 1.0;
    CartesianPosition original, rotated;
    for (unsigned slot = 0; slot < sources.size(); ++slot) {
        const auto& source = sources[slot];
        const auto& point = source.points.at(period);
        constexpr int angles[]{0, -30, 30, -110, 110};
        const int angle = slot == 3 && tick == 3 ? -30 : angles[multi ? slot : slot + 1];
        const bool active = !multi || tick == 0 || tick >= 4 || (slot >= 1 && slot <= 3);
        CHECK(source.object_id == 7 && source.source_index == slot && source.active);
        CHECK(source.rem == sources.front().rem && source.smoothing_code == source.rem->smoothing_code);
        CHECK(point.active == active && point.gain == gains[tick] && point.azimuth_degrees == angle);

        const auto id = ElementId{1793 + slot};
        const auto element = std::ranges::find(elements, id, &SceneElement::id);
        CHECK(element != elements.end() && element->layout_mixes.size() == 2);
        const auto& object = std::get<MonoObject>(element->content);
        CHECK(object.signal == SignalId{769 + (multi ? 0u : slot)});
        CHECK(scene.frame->gain_smoothing(id) == (source.smoothing_code == 31u ? 0.9999 : 0.0));
        const auto sample = 512 * tick;
        const auto state = sample_physical(std::get<PhysicalRamp>(motion_at(object, sample)), sample);
        CHECK(std::abs(state.gain - (active ? factor * gains[tick] : 0.0)) < 1e-12);
        const auto polar = to_polar(state.position);
        CHECK(polar && std::abs(polar->distance - 1) < 1e-12);
        if (!adjusted) CHECK(std::abs(polar->azimuth + angle) < 1e-10);
        if (active) {
            const auto raw_direction = *to_cartesian({-double(angle), 0, 1});
            original.x += raw_direction.x;
            original.y += raw_direction.y;
            rotated.x += state.position.x;
            rotated.y += state.position.y;
            rotated.z += state.position.z;
        }

        // Every position suppresses panning on a match. Only slot 0
        // carries the type 7 row, including while its point is inactive.
        const auto& mix = element->layout_mixes.at(period);
        CHECK(mix.begin == 512 * period && mix.end == mix.begin + 512);
        CHECK(!mix.fallback && !mix.extend && std::ranges::equal(mix.layout, roles, {}, &Speaker::role));
        std::size_t count = 0;
        for (const auto& term : expected) {
            if (term.input != slot) continue;
            CHECK(std::ranges::any_of(mix.terms, [&](const auto& t) {
                return t.signal == object.signal && t.output == term.output && std::abs(t.gain - factor * term.coefficient * gains[tick]) < 1e-12;
            }));
            ++count;
        }
        CHECK(mix.terms.size() == count);
    }
    if (adjusted) {
        const auto before = *to_polar(original);
        const auto after = *to_polar(rotated);
        CHECK(std::abs(after.distance - before.distance) < 1e-12);
        CHECK(std::abs(after.azimuth - before.azimuth + 30) < 1e-10);
        CHECK(std::abs(after.elevation - 20) < 1e-10);
    }
}

void stream(bool multi, bool adjusted) {
    const auto encoded = point_rem(multi, multi ? 0 : 31, adjusted);
    std::span<const std::uint8_t> input(encoded);
    DtsUhdDirectoryProbe probe;
    std::vector<DtsUhdAdjustment> requests;
    if (adjusted) requests.push_back({7, -20 * std::log10(2), -30, 20});
    DtsUhdSceneDecoder decoder({}, {}, {}, {}, {}, {}, requests);
    for (unsigned au = 0; au < 3; ++au) {
        const auto packet = probe.probe_frame(input, true);
        CHECK(packet.status == DtsProbeStatus::frame_ready);
        if (au == 1) {
            // Cut the signed matrix after the inherited tick. Only the
            // fork that received the truncated metadata needs a new sync.
            auto branch = decoder.clone(2);
            auto cut = packet.frame;
            auto& chunk = cut.metadata.at(0).bytes;
            chunk = chunk.first(chunk.size() - 2);
            const auto failed = branch.decode(cut, 2, 1024);
            CHECK(!failed && failed.stage == DtsUhdSceneStage::metadata);
            CHECK(failed.error == "short_dts_uhd_object_metadata");
            CHECK(branch.decode(packet.frame, 2, 1024).error == "dts_uhd_scene_sync_required");
            CHECK(branch.decode(DtsUhdDirectoryProbe{}.probe_frame(encoded, true).frame, 2, 0));
        }
        const auto scene = decoder.decode(packet.frame, 1, au * 1024);
        CHECK(scene && scene.waveform_count == (multi ? 1u : 2u));
        CHECK(scene.metadata.sources.size() == (multi ? 5u : 2u));
        CHECK(scene.frame->data().elements.size() == scene.metadata.sources.size());
        const auto& track = scene.metadata.sources.front().rem;
        CHECK(track && track->periods.size() == 2 && track->periods[0] && track->periods[1]);
        CHECK(track->smoothing_code == (!multi && au < 2 ? 31u : 0u));
        check_period(scene, multi, au * 2, adjusted);
        check_period(scene, multi, au * 2 + 1, adjusted);
        input = input.subspan(packet.consumed_bytes);
    }
    CHECK(input.empty());
}

// Object 7 switches between a positional target and a stereo matrix at
// a sync boundary. Object 11 owns the other XLL slot and stays inactive.
Bytes sync_packet(bool multi, bool matrix, unsigned input, bool silent) {
    auto md = group_data::header(true, {7, 11});
    md.put(3, 5); md.put(3, multi ? 7 : 6); md.put(3, 7); md.put(1, 0);
    uhd_fixture::variable(md, 3, {1, 4, 4, 8});
    md.put(4, input); md.put(2, 0);
    if (!multi) md.put(2, 0);
    md.put(1, matrix); md.put(1, 0); // Basic renderer.
    md.put(2, 3); md.put(6, silent && !matrix ? 0 : 60);
    if (multi) uhd_fixture::variable(md, 2, {2, 3, 4, 5});
    for (unsigned i = 0; i < (multi ? 3u : 1u); ++i) {
        if (multi) md.put(2, i);
        md.put(2, 1); md.put(8, 100); md.put(1, 0); // FL
    }
    if (matrix) {
        md.put(3, 0); md.put(13, 2); md.put(1, 0); // Stereo
        md.put(2, silent ? 0 : 1);
        if (!silent) md.put(6, 60);
    }
    md.put(2, 3); md.put(5, 31); md.put(1, 0);
    group_data::source(md, 1 - input, {140}, 60, true, false);
    auto [common, set] = xll(512, silent ? 512 : 0);
    return uhd_fixture::frame(true, {md.data}, {{2, 0x40, common}, {3, 0x41, set}},
                              true, 512, 2, 0, {uhd_fixture::Presentation{}}, true);
}

void continuity(bool multi, bool start_with_matrix) {
    std::bitset<256> selection;
    selection.set(7);
    DtsUhdSceneDecoder decoder(selection);
    const auto first = sync_packet(multi, start_with_matrix, 0, false);
    const auto start = decoder.decode(DtsUhdDirectoryProbe{}.probe_frame(first, true).frame, 0, 0);
    CHECK(start && start.frame->gain_history_resets().empty());
#ifdef OOA_TEST_EAR_RENDERER
    auto output = EarRenderer::create(make_layout(LayoutPreset::stereo), 48000, 0).renderer;
    CHECK(output && output->process(*start.frame).audio);
#endif
    for (unsigned slot : {0u, 1u}) {
        auto fork = decoder.clone(1);
        const auto next = sync_packet(multi, !start_with_matrix, slot, true);
        const auto scene = fork.decode(DtsUhdDirectoryProbe{}.probe_frame(next, true).frame, 1, 512);
        CHECK(scene && scene.frame->data().elements.size() == (multi ? 3u : 1u));
        for (const auto& element : scene.frame->data().elements)
            CHECK(scene.frame->gain_history_resets().contains(element.id) == (slot == 1));
#ifdef OOA_TEST_EAR_RENDERER
        const auto audio = output->clone(1)->process(*scene.frame);
        CHECK(audio.audio);
        const auto& samples = scene.frame->plane(SignalId{769})->samples;
        const auto initial = (multi && !start_with_matrix ? 3 : 1) * (1 - std::pow(.9999, 512));
        for (unsigned i = 0; i < 512; ++i) {
            const double expected = slot ? 0 : samples[i] * initial * std::pow(.9999, i + 1);
            CHECK(std::abs(audio.audio->planes[0][i] - expected) < 1e-7);
        }
#endif
    }
}

void malformed() {
    auto enhanced = point_rem_data::definition(true);
    enhanced.put(2, 3); // REM and enhanced renderer.
    CHECK(DtsUhdObjects{}.parse(enhanced.data, true, 512).error == "short_dts_uhd_object_metadata");

    auto pair = point_rem_data::definition(false);
    pair.put(2, 2); pair.put(1, 0); // Basic renderer, unity gain.
    point_rem_data::positions(pair, false, 0);
    pair.put(3, 0); pair.put(13, 2); pair.put(1, 0); // Unsigned stereo.
    pair.put(2, 0); pair.put(2, 1); // Only the second waveform contributes.
    pair.put(6, 61);
    CHECK(DtsUhdObjects{}.parse(pair.data, true, 512).error == "invalid_dts_uhd_rem_coefficient");
}
} // namespace

int main() try {
    malformed();
    for (bool multi : {false, true}) {
        stream(multi, false);
        stream(multi, true);
        continuity(multi, true);
        continuity(multi, false);
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
