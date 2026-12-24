// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/oamd_renderer.hpp>
#endif
#ifdef OOA_HAVE_SCENE_BINAURAL
#include "../src/renderers/scene_binaural.hpp"
#endif

#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

constexpr std::uint64_t epoch = 0x100000007;

void presentation(const DtsPcmResult& pcm, unsigned channels) {
    CHECK(pcm && pcm.channels == channels);
    const auto scene = bind_dts_scene(pcm, epoch, -512);
    CHECK(scene);
    const auto& data = scene.frame->data();
    CHECK(data.info.epoch == epoch && data.info.start_sample == -512);
    CHECK(data.info.sample_rate == 48000 && data.info.sample_count == 512);
    CHECK(!data.info.codec_valid.begin && !data.info.codec_valid.end);
    CHECK(data.elements.size() == 1 && data.elements[0].id == ElementId{1});
    const auto& bed = std::get<DirectSpeakers>(data.elements[0].content);
    CHECK(bed.layout.size() == channels && data.planes.size() == channels);
    CHECK(bed.iamf_gains.empty());
    for (std::size_t c = 0; c < channels; ++c) {
        CHECK(!bed.layout[c].position && bed.layout[c].role == pcm.speakers[c]);
        CHECK(bed.playback_role(c) == pcm.speakers[c]);
        CHECK(scene.frame->plane(bed.signals[c]) == &data.planes[c]);
        for (std::size_t i = 0; i < pcm.frames; ++i)
            CHECK(data.planes[c].samples[i] == pcm.pcm[i * channels + c]);
    }

#ifdef OOA_TEST_EAR_RENDERER
    const auto preset = channels == 6 ? OamdLayout::surround_5_1 :
                        channels == 8 ? OamdLayout::surround_7_1 : OamdLayout::surround_7_1_4;
    auto setup = EarRenderer::create(make_oamd_layout(preset), pcm.sample_rate, epoch);
    CHECK(setup.renderer);
    const auto output = setup.renderer->process(*scene.frame);
    CHECK(output.audio && output.audio->planes.size() == channels);
    for (std::size_t c = 0; c < channels; ++c) {
        CHECK(output.audio->layout[c].role == pcm.speakers[c]);
        CHECK(output.audio->planes[c] == data.planes[c].samples);
    }
#endif

#ifdef OOA_HAVE_SCENE_BINAURAL
    auto ears = SceneBinauralRenderer::create({.epoch = epoch}).renderer;
    CHECK(ears);
    const auto block = ears->process(*scene.frame);
    CHECK(block.audio && block.audio->planes.size() == 2 && block.audio->info.start_sample == -512);
    const auto tail = ears->flush();
    CHECK(tail.audio && tail.audio->planes.size() == 2 && tail.audio->info.start_sample == 0);
    for (const auto& plane : tail.audio->planes)
        CHECK(std::ranges::any_of(plane, [](float sample) { return sample != 0; }));
#endif
}

void decoded_beds() {
    auto bytes = core(192, true);
    presentation(DtsDecoder{}.decode(bytes), 6);
    const auto extension = exss(8, 24, true, true, 512, true, Heights::original);
    bytes.insert(bytes.end(), extension.begin(), extension.end());
    presentation(DtsDecoder{DtsPresentation::compatibility_bed}.decode(bytes), 8);
    presentation(DtsDecoder{}.decode(bytes), 12);
}

// C, L, R, Cs, Lsr, Rsr, Lss, Rss are coded in mask order. Both
// original selectors place Cs after the two surround pairs in playback.
void extended_bed_identity() {
    using enum SpeakerRole;
    Bytes body;
    append_sets(body, {{8, 0, 0x7c7}}, 24);
    const auto bytes = wrap_xll(xll_frame(body, 1), 8, 24, false, true, 512, true, std::nullopt);
    const std::vector expected{front_left, front_right, centre, side_left, side_right,
                               rear_left, rear_right, back_centre};
    constexpr unsigned coded[]{1, 2, 0, 6, 7, 4, 5, 3};
    for (auto mode : {DtsPresentation::automatic, DtsPresentation::compatibility_bed}) {
        const auto pcm = DtsDecoder{mode}.decode(bytes);
        CHECK(pcm && pcm.speakers == expected);
        const auto scene = bind_dts_scene(pcm, epoch, 0);
        CHECK(scene);
        for (unsigned ch = 0; ch < expected.size(); ++ch) {
            const auto* plane = scene.frame->plane(SignalId{static_cast<unsigned>(expected[ch]) + 1});
            CHECK(plane && plane->samples.size() == 512);
            for (unsigned i = 0; i < 512; ++i)
                CHECK(plane->samples[i] * 0x1p23 == sample(coded[ch], i));
        }
    }
}

void ownership_and_identity() {
    DtsPcmResult pcm{.profile = DtsPcmProfile::core_96_24, .sample_rate = 96000, .frames = 2, .channels = 2,
                     .speakers = {SpeakerRole::front_left, SpeakerRole::front_right},
                     .pcm = {1.25f, -0.5f, -1.5f, 0.25f}};
    const auto first = bind_dts_scene(pcm, epoch, 0);
    std::swap(pcm.speakers[0], pcm.speakers[1]);
    pcm.pcm = {-0.5f, 1.25f, 0.25f, -1.5f};
    const auto next = bind_dts_scene(pcm, epoch, 2);
    pcm = {};
    CHECK(first && next && next.frame->data().info.sample_rate == 96000);
    CHECK(next.frame->data().info.start_sample == 2 && next.frame->data().info.sample_count == 2);
    for (const auto* frame : {first.frame.get(), next.frame.get()}) {
        const auto* left = frame->plane(SignalId{1});
        const auto* right = frame->plane(SignalId{2});
        CHECK(left && left->samples == std::vector<float>({1.25f, -1.5f}));
        CHECK(right && right->samples == std::vector<float>({-0.5f, 0.25f}));
    }
}

void invalid_input() {
    CHECK(!bind_dts_scene({}, epoch, 0));
    auto pcm = DtsDecoder{}.decode(core());
    CHECK(pcm);
    CHECK(bind_dts_scene(pcm, epoch, std::numeric_limits<std::int64_t>::max()).error == FrameError::invalid_interval);
    pcm.pcm.pop_back();
    CHECK(bind_dts_scene(pcm, epoch, 0).error == FrameError::invalid_pcm_length);
    pcm.pcm.push_back(0.0f);
    pcm.speakers.pop_back();
    CHECK(bind_dts_scene(pcm, epoch, 0).error == FrameError::invalid_bed);
    pcm.speakers.push_back(SpeakerRole::front_left);
    CHECK(bind_dts_scene(pcm, epoch, 0).error == FrameError::duplicate_signal_id);
}
} // namespace

int main() {
    decoded_beds();
    extended_bed_identity();
    ownership_and_identity();
    invalid_input();
}
