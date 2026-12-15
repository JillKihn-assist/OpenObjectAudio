// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_point_activity.hpp"
#include "fixtures/dts_uhd_new_points.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using dts_uhd_fixture::Bits;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr double lambda = 0.9978;
constexpr double initial_gain = 23170.0 / 32768;
constexpr double reduced_gain = 16423.0 / 32768;

void check_points(const DtsUhdObjectFrame& md, const SceneFrame& scene, unsigned au, unsigned last = 0b11111) {
    CHECK(md.sources.size() == 6 && scene.data().elements.size() == 6);
    CHECK(scene.gain_history_resets().empty());
    CHECK(scene.data().planes.size() == 2 && scene.data().info.sample_count == 2048);
    for (unsigned channel = 0; channel < 2; ++channel) {
        const auto* plane = scene.plane(SignalId{769 + channel});
        CHECK(plane && plane->samples.size() == 2048);
        for (unsigned i = 0; i < 2048; ++i)
            CHECK(plane->samples[i] == dts_uhd_fixture::sample(channel, au * 2048 + i) / 32768.0f);
    }

    for (unsigned slot = 0; slot < 5; ++slot) {
        const auto& source = md.sources[slot];
        CHECK(source.object_id == 7 && source.source_index == slot && source.active);
        CHECK(source.points.size() == 4 && source.smoothing_code == 22);
        const ElementId id{1793 + slot};
        const auto& elements = scene.data().elements;
        const auto it = std::ranges::find(elements, id, &SceneElement::id);
        CHECK(it != elements.end() && std::abs(scene.gain_smoothing(id) - lambda) < 1e-12);
        const auto& object = std::get<MonoObject>(it->content);
        CHECK(object.signal == SignalId{770});
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned period = au * 4 + i;
            const unsigned mask = period == 1 ? 0b01101 : au == 1 ? 0b01011 : au == 2 ? last : 0b11111;
            const bool member = (mask & (1u << slot)) != 0;
            const double gain = au == 0 ? initial_gain : reduced_gain;
            constexpr int angles[]{-30, 0, 30, -110, 110};
            const int angle = angles[slot >= 3 && period >= 2 ? 7 - slot : slot];
            const auto& point = source.points[i];
            CHECK(point.active == member && point.tick_offset == 512 * i);
            CHECK(point.gain == gain && point.radius == 1.0);
            CHECK(point.azimuth_degrees == angle && point.elevation_degrees == 0.0);
            const auto sample = period * 512;
            const auto& ramp = std::get<PhysicalRamp>(motion_at(object, sample));
            const auto state = sample_physical(ramp, sample);
            CHECK(state.gain == (member ? gain : 0.0));
            const auto position = to_polar(state.position);
            CHECK(position && std::abs(position->azimuth + angle) < 1e-10);
        }
    }
}

Bits prediction(unsigned count, bool active = true) {
    Bits md;
    md.put(8, 1); md.put(1, 0); md.put(4, 0); md.put(5, 7);
    md.put(1, 1); md.put(1, active);
    md.put(2, 2); // Update positions, hold gain.
    uhd_fixture::variable(md, count - 1, {2, 3, 4, 5});
    return md;
}

// Branch at the end of the three-point AU, with slots 2 and 4 absent.
void other_predictions(const DtsUhdObjects& prior) {
    const auto reject = [&](const Bits& md, std::string_view reason) {
        auto branch = prior;
        const auto result = branch.parse(md.data, false, 2048);
        CHECK(!result && result.error == reason && result.sources.empty());
        CHECK(branch.parse(md.data, false, 2048).error == "dts_uhd_object_sync_required");
    };
    auto duplicate = prediction(3);
    duplicate.put(2, 3); duplicate.put(2, 0); duplicate.put(2, 3);
    reject(duplicate, "invalid_dts_uhd_source_index");
    auto unknown = prediction(5);
    unknown.put(3, 5);
    reject(unknown, "invalid_dts_uhd_source_index");
    reject(prediction(6), "unsupported_dts_uhd_source_count_change");
    auto neither = prediction(4);
    neither.put(8, 0); // Duplicate slot zero under both widths.
    reject(neither, "invalid_dts_uhd_source_index");

    // The returned point has update bits for radius, azimuth and elevation.
    // The inactive object still carries a new position for subsequent use.
    auto changed = prediction(5, false);
    changed.put(3, 4); changed.put(2, 1); changed.put(8, 100); changed.put(1, 1);
    reject(changed, "short_dts_uhd_object_metadata");
    changed.put(7, 80); // +30° elevation.
    changed.put(3, 3); changed.put(2, 0);
    changed.put(3, 2); changed.put(1, 0);
    changed.put(3, 1);
    changed.put(3, 0); changed.put(1, 0);
    changed.put(5, 0);
    auto branch = prior;
    const auto off = branch.parse(changed.data, false, 2048);
    CHECK(off && off.sources.size() == 6 && !off.sources[4].active);
    CHECK(off.sources[4].points.front().active);
    Bits hold;
    hold.put(8, 1); hold.put(1, 0); hold.put(4, 0); hold.put(5, 7);
    hold.put(2, 3); hold.put(6, 0); // Active, no updates.
    const auto on = branch.parse(hold.data, false, 2048);
    CHECK(on && on.sources.size() == 6 && on.sources[4].active);
    const auto& point = on.sources[4].points.front();
    CHECK(point.active && point.azimuth_degrees == -30 && point.elevation_degrees == 30);
}

#ifdef OOA_TEST_EAR_RENDERER
// Repeat the sync AU. Indices 0..2 remain continuous. The other two
// indices reuse their IDs but first appear halfway through each AU.
void repeated_sync() {
    using dts_uhd_fixture::NewPoint;
    using enum SpeakerRole;
    for (auto policy : {NewPoint::defaults, NewPoint::start}) {
        const bool positioned = policy == NewPoint::start;
        const auto bytes = dts_uhd_fixture::new_points(policy);
        DtsUhdDirectoryProbe probe;
        const auto result = probe.probe_frame(bytes, true);
        CHECK(result.status == DtsProbeStatus::frame_ready && result.frame.sync_frame);
        DtsUhdSceneDecoder decoder({}, DtsUhdIndexWidth::automatic, DtsUhdScale::strict, std::nullopt,
                                   positioned ? DtsUhdNewPoints::point_start : DtsUhdNewPoints::object_defaults);
        auto renderer = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, 1).renderer;
        CHECK(renderer);
        const GainHistoryResets restarts{ElementId{1796}, ElementId{1797}};
        for (unsigned au = 0; au < 2; ++au) {
            const auto scene = decoder.decode(result.frame, 1, au * 1024);
            CHECK(scene && scene.frame->gain_history_resets() == restarts);
            const auto rendered = renderer->process(*scene.frame);
            CHECK(rendered.audio && rendered.audio->planes.size() == 6);
            const auto& audio = *rendered.audio;
            for (unsigned c = 0; c < 6; ++c) {
                const auto role = audio.layout[c].role;
                CHECK(audio.planes[c].size() == 1024);
                for (unsigned i = 0; i < 1024; ++i) {
                    const auto front = 1 - std::pow(lambda, au * 1024 + i + 1);
                    const auto added = i < 512 ? 0.0 : 1 - std::pow(lambda, i - 512 + 1);
                    double gain = 0;
                    if (role == front_left || role == front_right || role == centre) gain = front;
                    if (positioned && (role == surround_left || role == surround_right)) gain = added;
                    if (!positioned && role == centre) gain += 2 * added;
                    const auto expected = gain * initial_gain * dts_uhd_fixture::sample(1, i) / 32768;
                    CHECK(std::abs(audio.planes[c][i] - expected) < 1e-6);
                }
            }
        }
    }
}

// TS 103 584 §§5.2.4–5, 6.5.1. Compute the response of one smoother
// per speaker for the shared waveform, from the authored 5.1 positions.
// Each step has a closed form, independent of decoder or element state.
double expected_gain(SpeakerRole role, unsigned sample, unsigned last) {
    using enum SpeakerRole;
    if (role == lfe) return 0;
    const auto step = [&](unsigned start, double gain) {
        return sample < start ? 0.0 : gain * (1 - std::pow(lambda, sample - start + 1));
    };
    double gain = step(0, initial_gain);
    if (role == centre || role == surround_right)
        gain += step(512, -initial_gain) + step(1024, initial_gain);
    if (role == front_right || role == surround_left)
        gain += step(2048, -initial_gain) + step(4096, reduced_gain);
    else
        gain += step(2048, reduced_gain - initial_gain);
    if ((role == surround_left && !(last & 0x10)) || (role == surround_right && !(last & 0x08)))
        gain -= step(4096, reduced_gain);
    return gain;
}

void check_render(const RenderedAudio& audio, unsigned au, unsigned last = 0b11111) {
    CHECK(audio.planes.size() == 6 && audio.layout.size() == 6);
    for (unsigned c = 0; c < 6; ++c) {
        const auto role = audio.layout[c].role;
        CHECK(audio.planes[c].size() == 2048);
        for (unsigned i = 0; i < 2048; ++i) {
            const unsigned sample = 2048 * au + i;
            double expected = expected_gain(role, sample, last) * dts_uhd_fixture::sample(1, sample);
            if (role == SpeakerRole::centre) expected += dts_uhd_fixture::sample(0, sample);
            if (std::abs(audio.planes[c][i] - expected / 32768) < 1e-6) continue;
            throw std::runtime_error("5.1 channel " + std::to_string(c) + ", sample " + std::to_string(sample) +
                                     ", expected " + std::to_string(expected / 32768) +
                                     ", got " + std::to_string(audio.planes[c][i]));
        }
    }
}
#endif

// At the third AU, restore one of the two missing points, or both while
// dropping the other surround. The shared PCM continues at sample 4096.
dts_uhd_fixture::Bytes four_points(bool wide) {
    auto md = prediction(4);
    if (wide) {
        // The two-bit interpretation repeats index 0.
        md.put(3, 0); md.put(1, 0);
        md.put(3, 1);
        md.put(3, 2); md.put(1, 0);
        md.put(3, 4); md.put(3, 0);
    } else {
        // The three-bit interpretation starts at unregistered index 6.
        md.put(2, 3); md.put(2, 0);
        md.put(2, 2); md.put(1, 0);
        md.put(2, 1);
        md.put(2, 0); md.put(1, 0);
    }
    md.put(5, 0);
    while ((13 + md.data.size() + 2) % 4) md.data.push_back(0);
    auto [common, set] = dts_uhd_fixture::xll(2048, 4096);
    return uhd_fixture::frame(false, {md.data},
        {{2, 0x40, std::move(common), false}, {3, 0x41, std::move(set), false}}, true, 2048);
}

void activity() {
    const auto bytes = dts_uhd_fixture::point_activity();
    std::span<const std::uint8_t> remaining(bytes);
    DtsUhdDirectoryProbe probe;
    DtsUhdObjects objects;
    DtsUhdSceneDecoder decoder;
    std::uint64_t epoch = 1;
#ifdef OOA_TEST_EAR_RENDERER
    auto renderer = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, epoch).renderer;
    CHECK(renderer);
#endif
    for (unsigned au = 0; au < 3; ++au) {
        const auto result = probe.probe_frame(remaining, true);
        CHECK(result.status == DtsProbeStatus::frame_ready);
        const auto& frame = result.frame;
        CHECK(frame.sync_frame == (au == 0) && frame.metadata.size() == 1);
        const auto md = objects.parse(frame.metadata.front().bytes, frame.sync_frame, frame.frame_duration);
        const auto scene = decoder.decode(frame, epoch, 2048 * au);
        CHECK(md && scene && scene.frame->data().info.epoch == epoch);
        check_points(md, *scene.frame, au);
#ifdef OOA_TEST_EAR_RENDERER
        const auto rendered = renderer->process(*scene.frame);
        CHECK(rendered.audio);
        check_render(*rendered.audio, au);
#endif
        if (au == 1) {
            other_predictions(objects);
            for (bool wide : {false, true}) {
                const unsigned last = wide ? 0b10111 : 0b01111;
                const auto branch_bytes = four_points(wide);
                auto branch_probe = probe;
                const auto third = branch_probe.probe_frame(branch_bytes, true);
                CHECK(third.status == DtsProbeStatus::frame_ready);
                const auto decoded = decoder.clone(3).decode(third.frame, 3, 4096);
                CHECK(decoded);
                check_points(decoded.metadata, *decoded.frame, 2, last);
#ifdef OOA_TEST_EAR_RENDERER
                auto branch_renderer = renderer->clone(3);
                CHECK(branch_renderer);
                const auto branch_audio = branch_renderer->process(*decoded.frame);
                CHECK(branch_audio.audio);
                check_render(*branch_audio.audio, 2, last);
#endif
            }
            // Resume from a checkpoint while the missing points still decay.
            decoder = decoder.clone(++epoch);
#ifdef OOA_TEST_EAR_RENDERER
            renderer = renderer->clone(epoch);
            CHECK(renderer);
#endif
        }
        remaining = remaining.subspan(result.consumed_bytes);
    }
    CHECK(remaining.empty());
}
} // namespace

int main() try {
    activity();
#ifdef OOA_TEST_EAR_RENDERER
    repeated_sync();
#endif
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
