// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_object_stream.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace {
using namespace ooa;
using uhd_fixture::Bits;
using uhd_fixture::Bytes;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

constexpr std::uint64_t epoch = 0x100000007;

// TS 103 491 Tables 7-22, 7-32 and 7-34. Object 9 covers channels 0 and 1
// of chunk 3. Source 0 moves from left to right at +30 degrees elevation.
// Source 1 stays in front. A gain change applies to both waveforms.
Bytes pair_metadata(unsigned radius = 32, std::optional<unsigned> lambda = 0, bool fixed = false) {
    Bits md;
    md.put(8, 1); md.put(1, 0); md.put(4, 0); md.put(5, 9); md.put(6, 0);
    md.put(1, 1); md.put(1, fixed); md.put(1, 1); // All renderers, active.
    md.put(3, 6); md.put(3, 7); md.put(1, 0);
    uhd_fixture::variable(md, 3, {1, 4, 4, 8});
    md.put(4, 0); md.put(2, 0); md.put(2, 1); md.put(2, 0);
    md.put(2, 3); md.put(6, 60); // Gain = 1.
    md.put(2, 3); md.put(6, radius);
    md.put(1, 1); md.put(8, 100);
    md.put(2, 3); md.put(7, 80);
    md.put(3, 0); // Source 1 uses all defaults.
    md.put(1, !fixed);
    if (!fixed) {
        md.put(1, 1); md.put(6, 48); // Gain = 16423 / 32768.
        md.put(2, 1); md.put(8, 140); md.put(1, 0); // Only azimuth changes.
    }
    md.put(1, lambda.has_value());
    if (lambda) { md.put(1, 1); md.put(5, *lambda); }
    md.put(1, 0);
    return md.data;
}

struct Stream {
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;

    DtsUhdSceneResult feed(bool sync, std::vector<Bytes> metadata, std::int64_t start = 0,
                           std::uint64_t id = epoch, unsigned chunk = 3) {
        auto [common, set] = dts_uhd_fixture::xll(1024);
        const auto bytes = uhd_fixture::frame(sync, std::move(metadata),
            {{2, 0x40, std::move(common), sync}, {chunk, 0x41, std::move(set), sync}}, true, 1024);
        const auto result = probe.probe_frame(bytes, true);
        CHECK(result.status == DtsProbeStatus::frame_ready);
        return decoder.decode(result.frame, id, start);
    }
};

ObjectState at(const SceneElement& element, std::int64_t sample) {
    const auto& object = std::get<MonoObject>(element.content);
    return sample_physical(std::get<PhysicalRamp>(motion_at(object, sample)), sample);
}

#ifdef OOA_TEST_EAR_RENDERER
void height_and_gain(const SceneFrame& scene) {
    auto setup = EarRenderer::create(make_layout(LayoutPreset::itu_2_5_0), 48000, epoch);
    CHECK(setup.renderer);
    const auto result = setup.renderer->process(scene);
    CHECK(result.audio && result.audio->planes.size() == 8);
    for (unsigned c = 0; c < 8; ++c) {
        const auto role = result.audio->layout[c].role;
        const auto& out = result.audio->planes[c];
        CHECK(out.size() == 1024);
        for (unsigned t = 0; t < 1024; ++t) {
            const auto top = t < 512 ? SpeakerRole::top_front_left : SpeakerRole::top_front_right;
            const auto gain = t < 512 ? 1.0 : 16423.0 / 32768;
            const int pcm = role == top ? dts_uhd_fixture::sample(0, t) :
                            role == SpeakerRole::centre ? dts_uhd_fixture::sample(1, t) : 0;
            CHECK(std::abs(out[t] - gain * pcm / 32768) < 1e-6);
        }
    }
}
#endif

void timed_sources() {
    Stream stream;
    auto first = stream.feed(true, {pair_metadata()}, -512);
    CHECK(first);
    const auto& data = first.frame->data();
    CHECK(data.info.epoch == epoch && data.info.sample_rate == 48000);
    CHECK(data.info.start_sample == -512 && data.info.sample_count == 1024);
    CHECK(data.elements.size() == 2 && data.planes.size() == 2);
    for (unsigned i = 0; i < 2; ++i) {
        const auto& element = data.elements[i];
        CHECK(element.id == ElementId{2305 + i}); // Object 9, source i.
        const auto& object = std::get<MonoObject>(element.content);
        CHECK(object.signal == SignalId{769 + i}); // Chunk 3, channel i.
        const auto* plane = first.frame->plane(object.signal);
        CHECK(plane && plane->samples.size() == 1024);
        for (unsigned t = 0; t < 1024; ++t)
            CHECK(plane->samples[t] == dts_uhd_fixture::sample(i, t) / 32768.0f);
        CHECK(at(element, -1).gain == 1.0 && at(element, 0).gain == 16423.0 / 32768);
    }
    const auto before = at(data.elements[0], -1).position;
    const auto after = at(data.elements[0], 0).position;
    CHECK(std::abs(before.x + std::sqrt(3.0) / 4) < 1e-12);
    CHECK(std::abs(before.y - 0.75) < 1e-12 && std::abs(before.z - 0.5) < 1e-12);
    CHECK(std::abs(after.x + before.x) < 1e-12);
    CHECK(std::abs(after.y - before.y) < 1e-12 && after.z == before.z);
    CHECK(at(data.elements[1], 0).position.y == 1.0);
#ifdef OOA_TEST_EAR_RENDERER
    height_and_gain(*first.frame);
#endif

    // Object 9, no changes to the sampled points. Activity gates playback.
    const auto off = stream.feed(false, {{0x01, 0x02, 0x60}}, 512);
    CHECK(off && off.frame->data().elements.empty() && off.frame->data().planes.size() == 2);
    const auto on = stream.feed(false, {{0x01, 0x02, 0x70}}, 1536);
    CHECK(on && on.frame->data().elements.size() == 2);
    const auto& resumed = on.frame->data().elements.front();
    CHECK(resumed.id == data.elements.front().id && at(resumed, 1536).position.x == after.x);
    CHECK(at(resumed, 1536).gain == 16423.0 / 32768);
}

void prediction_boundaries() {
    Stream stream;
    const auto fixed = pair_metadata(32, 0, true);
    CHECK(stream.feed(true, {fixed}));
    const auto inherited = stream.feed(false, {}, 1024);
    CHECK(inherited && inherited.frame->data().elements.size() == 2);
    CHECK(at(inherited.frame->data().elements.front(), 2047).position.x < 0);
    CHECK(!stream.feed(false, {}, 2049));
    CHECK(!stream.feed(false, {}, 2048));
    CHECK(stream.feed(true, {fixed}));
    CHECK(!stream.feed(false, {}, 1024, epoch + 1));
    CHECK(stream.feed(true, {fixed}));
    stream.decoder.reset();
    CHECK(!stream.feed(false, {}, 1024));
    CHECK(!stream.feed(true, {fixed}, std::numeric_limits<std::int64_t>::max() - 1023));
}

void rejected_bindings() {
    Stream stream;
    CHECK(stream.feed(true, {pair_metadata(16)}).error == "unsupported_dts_uhd_object_radius");
    CHECK(stream.feed(true, {pair_metadata(32, 31)}).error == "unsupported_dts_uhd_object_smoothing");
    CHECK(stream.feed(true, {pair_metadata(32, {})}).error == "unsupported_dts_uhd_object_smoothing");
    CHECK(stream.feed(true, {pair_metadata()}, 0, epoch, 4).error == "missing_dts_uhd_object_waveform");
    // IDs 9 and 5 both point to the second waveform in chunk 3.
    CHECK(stream.feed(true, {{1, 0x0a, 0x4a, 5, 0xdd, 8, 0x80, 0x0c, 0x0b, 0xba, 0x11, 0, 0x18, 0}}).error ==
          "unsupported_dts_uhd_shared_waveform");
    // One source mapped to the second waveform leaves the first unassigned.
    CHECK(stream.feed(true, {{1, 2, 0x40, 0xbb, 0xa1, 0x10, 0x0b, 0x27, 0x6b, 0x8c, 0x60, 0}}).error ==
          "unbound_dts_uhd_waveform");
    const auto predicted = stream.feed(false, {{1, 2, 0x70}}, 1024);
    CHECK(!predicted && predicted.error == "dts_uhd_scene_sync_required");
    CHECK(stream.feed(true, {pair_metadata()}));
}
} // namespace

int main() {
    timed_sources();
    prediction_boundaries();
    rejected_bindings();
}
