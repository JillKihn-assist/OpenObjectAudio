// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_object_stream.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
namespace fixture = dts_uhd_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr std::uint64_t epoch = 0x100000007;
constexpr std::int64_t start = -123;
constexpr double right_gain = 23170.0 / 32768; // TS 103 491 §5.2.2.1, index 54.

// All streams carry the same two waveforms over 1,024 metadata ticks.
// At tick 512 the sources swap sides, move to the surrounds or rise to
// the top-side pair. Channel 1 mirrors channel 0 about the median plane.
enum class Route { cross, surround, top_side };

struct Targets {
    SpeakerRole channel0, channel1;
    CartesianPosition position0;
};

Targets targets(Route route, unsigned index) {
    using enum SpeakerRole;
    constexpr double cos30 = 0.8660254037844386;
    if (index < 512) return {front_right, front_left, {0.5, cos30, 0}};
    if (route == Route::cross) return {front_left, front_right, {-0.5, cos30, 0}};
    if (route == Route::top_side) return {top_side_right, top_side_left, {cos30, 0, 0.5}};
    return {surround_right, surround_left, {0.9396926207859084, -0.3420201433256687, 0}};
}

std::vector<std::shared_ptr<const SceneFrame>> decode(Route route, fixture::Rate rate) {
    auto bytes = fixture::frame(route == Route::surround ? 512 : 1024, route == Route::top_side, rate);
    if (route == Route::surround) {
        const auto next = fixture::surround_update(rate);
        bytes.insert(bytes.end(), next.begin(), next.end());
    }
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    std::vector<std::shared_ptr<const SceneFrame>> scenes;
    std::span<const std::uint8_t> input{bytes};
    auto at = start;
    while (!input.empty()) {
        const auto directory = probe.probe_frame(input, true);
        if (directory.status != DtsProbeStatus::frame_ready)
            throw std::runtime_error(std::string(directory.error));
        CHECK(directory.consumed_bytes && directory.consumed_bytes <= input.size());
        const auto scene = decoder.decode(directory.frame, epoch, at);
        if (!scene) throw std::runtime_error(std::string(scene.error));
        scenes.push_back(scene.frame);
        input = input.subspan(directory.consumed_bytes);
        at += directory.frame.samples;
    }
    return scenes;
}

double pcm(unsigned channel, unsigned index) {
    return fixture::sample(channel, index) / 32768.0;
}

void check_sources(const SceneFrame& scene, unsigned offset, unsigned length, Route route, unsigned rate, unsigned multiplier) {
    const auto& data = scene.data();
    CHECK(data.info.epoch == epoch && data.info.sample_rate == rate);
    CHECK(data.info.start_sample == start + offset && data.info.sample_count == length);
    CHECK(data.elements.size() == 2 && data.planes.size() == 2);
    for (unsigned channel : {0u, 1u}) {
        // Object 7 (left at t=0) points at channel 1. Object 11 points at 0.
        const ElementId id{1u + 256u * (channel ? 7u : 11u)};
        const auto element = std::ranges::find(data.elements, id, &SceneElement::id);
        CHECK(element != data.elements.end());
        const auto& object = std::get<MonoObject>(element->content);
        CHECK(object.signal == SignalId{1u + 3u * 256u + channel});
        const auto* plane = scene.plane(object.signal);
        CHECK(plane && plane->samples.size() == length);
        for (unsigned i = 0; i < length; ++i) {
            const auto index = offset + i;
            CHECK(plane->samples[i] == pcm(channel, index));
            const auto at = start + index;
            const auto& step = std::get<PhysicalRamp>(motion_at(object, at));
            const auto state = sample_physical(step, at);
            const auto expected = targets(route, index / multiplier).position0;
            CHECK(std::abs(state.position.x - (channel ? -expected.x : expected.x)) < 1e-12);
            CHECK(std::abs(state.position.y - expected.y) < 1e-12);
            CHECK(std::abs(state.position.z - expected.z) < 1e-12);
            CHECK(state.gain == (channel ? 1.0 : right_gain));
        }
    }
}

#ifdef OOA_TEST_EAR_RENDERER
// Each authored direction coincides with an installed speaker. The expected
// signal is the original PCM times the single authored object gain.
void render(const std::vector<std::shared_ptr<const SceneFrame>>& scenes, Route route,
            LayoutPreset preset, unsigned rate, unsigned multiplier) {
    const auto layout = make_layout(preset);
    auto setup = EarRenderer::create(layout, rate, epoch);
    CHECK(setup.renderer && setup.renderer->supports_objects());
    unsigned index = 0;
    for (const auto& scene : scenes) {
        const auto result = setup.renderer->process(*scene);
        CHECK(result.audio && result.audio->planes.size() == layout.size());
        const auto& audio = *result.audio;
        CHECK(audio.info.start_sample == start + index);
        CHECK(audio.info.sample_count == scene->data().info.sample_count);
        for (const auto& plane : audio.planes) CHECK(plane.size() == audio.info.sample_count);
        for (unsigned i = 0; i < audio.info.sample_count; ++i, ++index) {
            const auto target = targets(route, index / multiplier);
            for (std::size_t c = 0; c < layout.size(); ++c) {
                const auto role = layout[c].role;
                double expected = 0;
                if (role == target.channel1) expected = pcm(1, index);
                if (role == target.channel0) expected = pcm(0, index) * right_gain;
                CHECK(std::abs(audio.planes[c][i] - expected) < 1e-6);
            }
        }
    }
    CHECK(index == 1024 * multiplier);
}
#endif

void clock_test(fixture::Rate codes, unsigned rate, unsigned multiplier) {
    const auto step = 512 * multiplier;
    const auto crossing = decode(Route::cross, codes);
    CHECK(crossing.size() == 1);
    check_sources(*crossing[0], 0, 2 * step, Route::cross, rate, multiplier);
    const auto surrounds = decode(Route::surround, codes);
    CHECK(surrounds.size() == 2);
    check_sources(*surrounds[0], 0, step, Route::surround, rate, multiplier);
    check_sources(*surrounds[1], step, step, Route::surround, rate, multiplier);
    const auto heights = decode(Route::top_side, codes);
    CHECK(heights.size() == 1);
    check_sources(*heights[0], 0, 2 * step, Route::top_side, rate, multiplier);
#ifdef OOA_TEST_EAR_RENDERER
    for (auto layout : {LayoutPreset::stereo, LayoutPreset::surround_5_1,
                        LayoutPreset::itu_2_5_0, LayoutPreset::surround_7_1_2_top_side})
        render(crossing, Route::cross, layout, rate, multiplier);
    for (auto layout : {LayoutPreset::surround_5_1, LayoutPreset::itu_2_5_0})
        render(surrounds, Route::surround, layout, rate, multiplier);
    for (auto layout : {LayoutPreset::surround_5_1_2_top_side, LayoutPreset::surround_7_1_2_top_side})
        render(heights, Route::top_side, layout, rate, multiplier);
#endif
}

} // namespace

int main() try {
    // TS 103 491 Table 6-14 clock codes and TS 102 114 Table 8-5 XLL rates.
    clock_test({0, 0, 2}, 32000, 1);
    clock_test({1, 0, 6}, 44100, 1);
    clock_test({2, 0, 12}, 48000, 1);
    clock_test({0, 1, 3}, 64000, 2);
    clock_test({1, 1, 7}, 88200, 2);
    clock_test({2, 1, 13}, 96000, 2);
    // Eight metadata periods at double rate exceed the single-rate frame
    // bound. Check the last update, final sample and the full span of the frame.
    const auto longest = fixture::frame(4096, false, {2, 1, 13});
    const auto directory = DtsUhdDirectoryProbe{}.probe_frame(longest, true);
    CHECK(directory.status == DtsProbeStatus::frame_ready);
    const auto decoded = DtsUhdSceneDecoder{}.decode(directory.frame, epoch, start);
    CHECK(decoded);
    check_sources(*decoded.frame, 0, 8192, Route::cross, 96000, 2);
    const auto& source = std::get<MonoObject>(decoded.frame->data().elements.front().content);
    CHECK(source.updates.size() == 7);
    CHECK(std::get<PhysicalRamp>(source.updates.back()).begin_sample == start + 7168);
    // An XLL set at 48 kHz cannot supply the 96 kHz declared by the directory.
    const auto mismatch = fixture::frame(512, false, {2, 1, 12});
    const auto parsed = DtsUhdDirectoryProbe{}.probe_frame(mismatch, true);
    CHECK(parsed.status == DtsProbeStatus::frame_ready);
    const auto rejected = DtsUhdSceneDecoder{}.decode(parsed.frame, epoch, 0);
    CHECK(!rejected && rejected.stage == DtsUhdSceneStage::audio);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
