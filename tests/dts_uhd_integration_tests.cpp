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

// All streams carry the same two original waveforms over 1,024 samples.
// At sample 512 the sources swap sides, move to the surrounds or rise to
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

std::vector<std::shared_ptr<const SceneFrame>> decode(Route route) {
    auto bytes = fixture::frame(route == Route::surround ? 512 : 1024, route == Route::top_side);
    if (route == Route::surround) {
        const auto next = fixture::surround_update();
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

void check_sources(const SceneFrame& scene, unsigned offset, unsigned length, Route route) {
    const auto& data = scene.data();
    CHECK(data.info.epoch == epoch && data.info.sample_rate == 48000);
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
            const auto expected = targets(route, index).position0;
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
            LayoutPreset preset) {
    const auto layout = make_layout(preset);
    auto setup = EarRenderer::create(layout, 48000, epoch);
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
            const auto target = targets(route, index);
            for (std::size_t c = 0; c < layout.size(); ++c) {
                const auto role = layout[c].role;
                double expected = 0;
                if (role == target.channel1) expected = pcm(1, index);
                if (role == target.channel0) expected = pcm(0, index) * right_gain;
                CHECK(std::abs(audio.planes[c][i] - expected) < 1e-6);
            }
        }
    }
    CHECK(index == 1024);
}
#endif
} // namespace

int main() try {
    const auto crossing = decode(Route::cross);
    CHECK(crossing.size() == 1);
    check_sources(*crossing[0], 0, 1024, Route::cross);
    const auto surrounds = decode(Route::surround);
    CHECK(surrounds.size() == 2);
    check_sources(*surrounds[0], 0, 512, Route::surround);
    check_sources(*surrounds[1], 512, 512, Route::surround);
    const auto heights = decode(Route::top_side);
    CHECK(heights.size() == 1);
    check_sources(*heights[0], 0, 1024, Route::top_side);
#ifdef OOA_TEST_EAR_RENDERER
    for (auto layout : {LayoutPreset::stereo, LayoutPreset::surround_5_1,
                        LayoutPreset::itu_2_5_0, LayoutPreset::surround_7_1_2_top_side})
        render(crossing, Route::cross, layout);
    for (auto layout : {LayoutPreset::surround_5_1, LayoutPreset::itu_2_5_0})
        render(surrounds, Route::surround, layout);
    for (auto layout : {LayoutPreset::surround_5_1_2_top_side, LayoutPreset::surround_7_1_2_top_side})
        render(heights, Route::top_side, layout);
#endif
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
