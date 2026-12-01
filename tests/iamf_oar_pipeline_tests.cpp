// SPDX-License-Identifier: Apache-2.0
// Authored IAMF stream -> IamfReader -> OarRenderer, and the same scenes
// rendered by OAR and, when built, by the library's libear renderer. Also
// element and parameter ID 0, and a position step on a 32 kHz parameter clock.
#include "fixtures/iamf_stream.hpp"
#include "ooa/oar_renderer.hpp"
#ifdef OOA_TEST_EAR_RENDERER
#include "ooa/renderer.hpp"
#endif

#include <cmath>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace iamf_fixture;
using namespace ooa;

namespace {
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr unsigned frame = 480;

struct Ids {
    unsigned object = 10, position = 40, bed = 20;
};

// One mono object at the given azimuths, one STEP position per unit, and a
// stereo bed; signals 0 (object), 1 and 2 (bed left and right).
Bytes stream(const std::vector<int>& azimuths, Ids ids = {}) {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(ids.object, 1, {0}));
    append(out, channel_element(ids.bed, 1, {1}, 1, 1));
    append(out, mix_presentation_obu(100, 48000, {{ids.object, 30, 0, ids.position, {{0, 0, 127}}}, {ids.bed, 31, 0, {}, {}}},
                                     32));
    for (std::size_t u = 0; u < azimuths.size(); ++u) {
        append(out, polar_block(ids.position, {{frame, 0, {{azimuths[u], 0, 127}}}}));
        std::vector<std::int16_t> object(frame), bed(2 * frame);
        for (unsigned n = 0; n < frame; ++n) {
            const auto t = std::int64_t(u) * frame + n;
            object[n] = tone(0, t);
            bed[2 * n] = tone(1, t);
            bed[2 * n + 1] = tone(2, t);
        }
        append(out, lpcm_frame(0, object));
        append(out, lpcm_frame(1, bed));
    }
    return out;
}

std::vector<IamfFrame> decode(const Bytes& bytes, std::vector<IamfElementInfo>& elements) {
    IamfReader reader;
    CHECK(reader.push(bytes) == IamfStatus::ok);
    const auto status = reader.finish();
    CHECK(status == IamfStatus::ok || status == IamfStatus::end_of_stream);
    std::vector<IamfFrame> frames;
    while (auto f = reader.pop()) frames.push_back(std::move(*f));
    elements = reader.elements();
    return frames;
}

double correlation(const std::vector<float>& a, const std::vector<float>& b) {
    double ab = 0, aa = 0, bb = 0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        ab += double(a[i]) * b[i];
        aa += double(a[i]) * a[i];
        bb += double(b[i]) * b[i];
    }
    return ab / std::sqrt(aa * bb + 1e-30);
}

std::vector<std::vector<float>> render_all(OarRenderer& r, const std::vector<IamfFrame>& frames) {
    std::vector<std::vector<float>> all(r.channels().size());
    for (const auto& f : frames) {
        std::vector<std::vector<float>> out;
        CHECK(r.render(f, out) == OarStatus::ok);
        for (std::size_t c = 0; c < out.size(); ++c) all[c].insert(all[c].end(), out[c].begin(), out[c].end());
    }
    return all;
}

std::vector<float> object_signal(const std::vector<IamfFrame>& frames, unsigned id) {
    std::vector<float> x;
    for (const auto& f : frames)
        for (const auto& e : f.elements)
            if (e.element_id == id) x.insert(x.end(), e.planes[0].samples.begin(), e.planes[0].samples.end());
    return x;
}

// Object element 0 with position parameter 0 next to bed element 1: the
// object's PCM, positions and rendering arrive like those of any other ID.
void test_zero_ids_render() {
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(stream({110, 110, 110}, {.object = 0, .position = 0, .bed = 1}), elements);
    CHECK(frames.size() == 3 && elements.size() == 2 && elements[0].id == 0 && elements[0].position_parameter_id == 0u);
    OarDiagnostic d;
    auto r = OarRenderer::create({OarTarget::surround_5_1, 48000, frame}, elements, d);
    CHECK(r);
    const auto out = render_all(*r, frames);
    const auto x = object_signal(frames, 0);
    CHECK(x.size() == 3 * frame && x[5] == tone(0, 5) / 32768.0f);
    // At +110 degrees the object reaches the left surround alone.
    for (std::size_t n = 1; n < x.size(); ++n) CHECK(std::abs(out[4][n] - x[n]) < 1e-5);
    for (const auto& f : frames) CHECK(f.scene && f.scene->data().planes.size() == 3);
}

// Positions on a 32 kHz clock: a STEP from +30 to -30 degrees at tick 1 of
// each unit takes effect at sample 1 (floor(1 * 48000 / 32000)); the renderer
// shows it one sample later, as it does for every position change.
void test_position_clock_steps_at_the_converted_sample() {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(10, 1, {0}));
    MixElement object{10, 30, 0, 40, {{0, 0, 127}}};
    object.position_rate = 32000;
    append(out, mix_presentation_obu(100, 48000, {object}, 32));
    for (unsigned u = 0; u < 3; ++u) {
        append(out, polar_block(40, {{1, 0, {{30, 0, 127}}}, {319, 0, {{-30, 0, 127}}}}));
        std::vector<std::int16_t> pcm(frame);
        for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(0, std::int64_t(u) * frame + n);
        append(out, lpcm_frame(0, pcm));
    }
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(out, elements);
    OarDiagnostic d;
    auto r = OarRenderer::create({OarTarget::surround_5_1, 48000, frame}, elements, d);
    CHECK(r && frames.size() == 3);
    const auto rendered = render_all(*r, frames);
    const auto x = object_signal(frames, 10);
    for (std::size_t u = 1; u < 3; ++u) {
        const auto n = u * frame;
        CHECK(std::abs(rendered[0][n + 1] - x[n + 1]) < 1e-5 && std::abs(rendered[1][n + 1]) < 1e-5);
        CHECK(std::abs(rendered[1][n + 2] - x[n + 2]) < 1e-5 && std::abs(rendered[0][n + 2]) < 1e-5);
    }
}

void test_stream_to_loudspeakers_and_ears() {
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(stream({30, 30, -110, -110}), elements);
    CHECK(frames.size() == 4 && elements.size() == 2);
    for (auto target : {OarTarget::surround_5_1, OarTarget::binaural}) {
        OarDiagnostic d;
        auto r = OarRenderer::create({target, 48000, frame}, elements, d);
        CHECK(r);
        std::vector<std::vector<float>> all(r->channels().size());
        for (const auto& f : frames) {
            std::vector<std::vector<float>> out;
            CHECK(r->render(f, out) == OarStatus::ok);
            for (std::size_t c = 0; c < out.size(); ++c) {
                for (float v : out[c]) CHECK(std::isfinite(v));
                all[c].insert(all[c].end(), out[c].begin(), out[c].end());
            }
        }
        // The bed's left signal leads the first output, its right signal the second.
        std::vector<float> left, right;
        for (const auto& f : frames) {
            for (const auto& e : f.elements)
                if (e.element_id == 20) {
                    left.insert(left.end(), e.planes[0].samples.begin(), e.planes[0].samples.end());
                    right.insert(right.end(), e.planes[1].samples.begin(), e.planes[1].samples.end());
                }
        }
        if (target == OarTarget::surround_5_1) {
            CHECK(correlation(all[0], left) > correlation(all[0], right) + 0.2);
            CHECK(correlation(all[1], right) > correlation(all[1], left) + 0.2);
        }
        // Headphones rendering mode 0 renders a channel element as stereo: the
        // bed reaches the ears directly, so their correlation with it stays high.
        if (target == OarTarget::binaural) CHECK(correlation(all[0], left) > 0.3 && correlation(all[1], right) > 0.3);
    }
}

#ifdef OOA_TEST_EAR_RENDERER
// The same IAMF scenes, bound to scene frames and rendered by libear, against
// OAR. Speaker energies per direction are printed for the validation record;
// both renderers must put a source at a loudspeaker direction mainly on it.
void test_oar_against_libear() {
    const std::vector<int> azimuths{0, 30, -30, 110, -110, 60, -60, 180};
    std::vector<IamfElementInfo> elements;
    auto frames = decode(stream(azimuths), elements);
    // Object only: drop the bed from both paths.
    std::vector<IamfElementInfo> object{elements[0]};
    OarDiagnostic d;
    auto oar = OarRenderer::create({OarTarget::surround_5_1, 48000, frame}, object, d);
    CHECK(oar);
    auto ear = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, 0);
    CHECK(ear.renderer);
    std::cout << "azimuth | renderer | L R C LFE Ls Rs (energy share)\n";
    for (std::size_t u = 0; u < frames.size(); ++u) {
        auto& f = frames[u];
        f.elements.erase(f.elements.begin() + 1);
        std::vector<std::vector<float>> oar_out;
        CHECK(oar->render(f, oar_out) == OarStatus::ok);
        // Scene frame for libear: the object's PCM and its bound position.
        SceneFrameData data = f.scene->data();
        data.planes.resize(1);
        data.elements.resize(1);
        auto scene = SceneFrame::create(data);
        CHECK(scene);
        const auto rendered = ear.renderer->process(*scene.frame);
        CHECK(rendered.error == RenderError::none && rendered.audio);
        const std::vector<std::vector<float>>* outputs[]{&oar_out, &rendered.audio->planes};
        for (const auto* out : outputs) {
            std::vector<double> e;
            double total = 0;
            for (const auto& c : *out) {
                double s = 0;
                for (std::size_t n = 100; n < c.size(); ++n) s += double(c[n]) * c[n];
                e.push_back(s);
                total += s;
            }
            std::cout << std::setw(4) << azimuths[u] << " | " << (out == &oar_out ? "OAR   " : "libear") << " |";
            for (double s : e) std::cout << ' ' << std::fixed << std::setprecision(3) << s / total;
            std::cout << '\n';
            if (azimuths[u] == 0 || std::abs(azimuths[u]) == 30 || std::abs(azimuths[u]) == 110) {
                const std::size_t expected = azimuths[u] == 0 ? 2 : azimuths[u] == 30 ? 0 : azimuths[u] == -30 ? 1
                                           : azimuths[u] == 110 ? 4 : 5;
                CHECK(e[expected] > 0.9 * total);
            }
        }
    }
}
#endif

} // namespace

int main() {
    try {
        test_stream_to_loudspeakers_and_ears();
        test_zero_ids_render();
        test_position_clock_steps_at_the_converted_sample();
#ifdef OOA_TEST_EAR_RENDERER
        test_oar_against_libear();
#endif
    } catch (const std::exception& error) {
        std::cerr << "iamf/oar pipeline test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
