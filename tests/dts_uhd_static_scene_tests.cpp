// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_static.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
namespace fixture = dts_uhd_fixture::static_data;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

constexpr std::uint64_t epoch = 17;

// TS 103 491 Tables 7-8 and 7-9. The first measurement is available
// before the rest of the block, including cold entry with update cleared.
void check_parameters(const DtsUhdStaticMetadata& info, bool nominal, bool complete) {
    CHECK(info.presentation_index == 0 && info.nominal == nominal && info.complete == complete);
    const std::vector<DtsUhdMeasurement> expected = nominal
        ? std::vector<DtsUhdMeasurement>{{28, 1, 3, -24}, {11, 2, 2, -29.5}, {41, 3, 1, -20.5}}
        : std::vector<DtsUhdMeasurement>{{32, 1, 4, -23}, {0, 10, 5, -40}};
    CHECK(info.measurement_count == expected.size());
    if (complete) CHECK(info.measurements == expected);
    else CHECK(info.measurements.size() == 1 && info.measurements.front() == expected.front());

    std::array<DtsUhdDrcProfile, 3> profiles{};
    if (complete && nominal) profiles[1].curve_index = 5;
    if (complete && !nominal) {
        CHECK(info.offline == true);
        profiles[0].curve_index = 15;
        profiles[0].curve_code = 11482;
        profiles[0].curve_parameters = {10, 4, 8, 5, -5, 8, -25};
        profiles[0].smoothing_codes = std::array<unsigned, 6>{5, 44, 20, 63, 33, 53};
        profiles[0].smoothing_parameters = {1, 100, 100, 2000, 10, 0.01};
        profiles[1].curve_index = 0;
    } else CHECK(!info.offline);
    CHECK(info.profiles == profiles);
}

const DtsUhdStaticMetadata& parameters(const DtsUhdSceneResult& result) {
    if (!result) throw std::runtime_error(std::string(result.error));
    CHECK(result.metadata.static_metadata.size() == 1);
    return result.metadata.static_metadata.front();
}

void sequential() {
    const auto bytes = fixture::stream();
    std::span<const std::uint8_t> remaining(bytes);
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
#ifdef OOA_TEST_EAR_RENDERER
    auto setup = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, epoch);
    CHECK(setup.renderer);
#endif
    for (unsigned au = 0; au < 7; ++au) {
        const unsigned start = au * 1024;
        const auto packet = probe.probe_frame(remaining, true);
        CHECK(packet.status == DtsProbeStatus::frame_ready);
        remaining = remaining.subspan(packet.consumed_bytes);
        const auto result = decoder.decode(packet.frame, epoch, start);
        const auto& info = parameters(result);
        const bool repeat = au == 2 || au == 3;
        CHECK(info.update == !repeat && info.reused == repeat);
        CHECK(info.packet_count == 2 && info.packet_bytes == (au < 4 ? 3u : 7u));
        CHECK(info.packets_received == (packet.frame.sync_frame ? 1u : 2u));
        check_parameters(info, au < 4, au != 0 && au != 4);

        const auto& data = result.frame->data();
        CHECK(data.info.start_sample == start && data.info.sample_count == 1024 && data.info.sample_rate == 48000);
        CHECK(data.elements.size() == 1 && data.elements[0].id == ElementId{1 + 256 * 7});
        const auto& object = std::get<MonoObject>(data.elements[0].content);
        const auto* wave = result.frame->plane(object.signal);
        CHECK(wave && wave->samples.size() == 1024);
#ifdef OOA_TEST_EAR_RENDERER
        const auto render = setup.renderer->process(*result.frame);
        CHECK(render.audio && render.audio->planes.size() == 6);
#endif
        // Neither the static loudness nor the DRC settings request a gain change.
        for (unsigned t = 0; t < 1024; ++t) {
            const auto sample = (t % 2 ? -1.0 : 1.0) * (1000 + start + t) / 32768;
            CHECK(wave->samples[t] == sample);
#ifdef OOA_TEST_EAR_RENDERER
            for (unsigned c = 0; c < 6; ++c) {
                const auto level = render.audio->layout[c].role == SpeakerRole::centre ? sample : 0.0;
                CHECK(std::abs(render.audio->planes[c][t] - level) < 1e-6);
            }
#endif
        }
    }
    CHECK(remaining.empty());
}

struct Reader {
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    std::uint64_t id = epoch;

    DtsUhdStaticMetadata read(unsigned au, bool single = false) {
        const auto raw = fixture::frame(au, single);
        const auto packet = probe.probe_frame(raw, true);
        CHECK(packet.status == DtsProbeStatus::frame_ready);
        const auto result = decoder.decode(packet.frame, id, au * 1024);
        return parameters(result);
    }
};

void clone_and_reset() {
    Reader original;
    check_parameters(original.read(0), true, false);
    Reader fork{original.probe, original.decoder.clone(epoch + 1), epoch + 1};
    check_parameters(original.read(1), true, true);
    original.decoder.reset();
    check_parameters(fork.read(1), true, true);

    // Only a contiguous reader can reuse complete parameters on this sync.
    Reader new_epoch{fork.probe, fork.decoder.clone(fork.id), fork.id + 1};
    const auto discontinuity = new_epoch.read(2);
    CHECK(!discontinuity.reused && !discontinuity.complete);
    const auto cached = fork.read(2);
    CHECK(!cached.update && cached.reused && cached.packets_received == 1);
    check_parameters(cached, true, true);
    const auto cold = original.read(2);
    CHECK(!cold.update && !cold.reused && cold.packets_received == 1);
    check_parameters(cold, true, false);
    const auto complete = original.read(3);
    CHECK(!complete.update && !complete.reused && complete.packets_received == 2);
    check_parameters(complete, true, true);
}

void single_packet() {
    Reader reader;
    for (unsigned au = 0; au < 7; ++au) {
        const auto info = reader.read(au, true);
        CHECK(info.update && !info.reused && info.packet_count == 1 && info.packets_received == 1);
        CHECK(info.packet_bytes == (au < 4 ? 6u : 14u));
        check_parameters(info, au < 4, true);
    }
}
} // namespace

int main() try {
    sequential();
    clone_and_reset();
    single_packet();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
