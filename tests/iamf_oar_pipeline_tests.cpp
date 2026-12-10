// SPDX-License-Identifier: Apache-2.0
// Authored IAMF stream -> IamfReader -> OarRenderer, and the same scenes
// rendered by OAR and, when built, by the library's libear renderer. Also
// element and parameter ID 0, a position step on a 32 kHz parameter clock,
// and Bezier gains and Cartesian paths across units.
#include "fixtures/iamf_stream.hpp"
#include "ooa/oar_renderer.hpp"
#ifdef OOA_TEST_EAR_RENDERER
#include "ooa/renderer.hpp"
#endif

#include <array>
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

// IAMF section 7.5.3 evaluated independently of the library: the sample time
// of the curve is a quadratic Bezier through n0, nc and n2, inverted here by
// bisection, and the value follows the same parameter.
double bezier_at(double n0, double nc, double n2, double start, double control, double end, double n) {
    double lo = 0, hi = 1;
    for (int i = 0; i < 200; ++i) {
        const double a = (lo + hi) / 2;
        ((1 - a) * (1 - a) * n0 + 2 * a * (1 - a) * nc + a * a * n2 < n ? lo : hi) = a;
    }
    const double a = (lo + hi) / 2;
    return (1 - a) * (1 - a) * start + 2 * a * (1 - a) * control + a * a * end;
}

// One mono object with a 16-bit Cartesian position on a 48 kHz parameter
// clock and an element mix gain on the presentation's 32 kHz clock, over
// four units of 480 samples. Each parameter is one block of four units sent
// with the first, so its subblocks run across unit boundaries.
Bytes curve_stream(const std::vector<GainSubblock>& gains, const std::vector<CartesianSubblock>& path) {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(10, 1, {0}));
    MixElement object{10, 30, 0, 40, {}};
    object.position_rate = 48000;
    object.cartesian_width = 16;
    object.default_cartesians = {{0, 32767, 0}};
    append(out, mix_presentation_obu(100, 32000, {object}, 32));
    for (unsigned u = 0; u < 4; ++u) {
        if (u == 0) {
            if (!gains.empty()) append(out, gain_block(30, gains));
            append(out, cartesian_block(40, 16, path));
        }
        std::vector<std::int16_t> pcm(frame);
        for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(0, std::int64_t(u) * frame + n);
        append(out, lpcm_frame(0, pcm));
    }
    return out;
}

// A Bezier mix gain and a Bezier Cartesian path cut by every unit boundary.
// The reader places each control point at floor((t_start + round(t_duration
// * k / 256)) * 48000 / rate) (IAMF section 7.5.3); the renderer applies the
// gain of the curve at every sample and moves the object to the curve's
// position at every position update, as a per-sample step path computed here
// would. A control point at relative time 0 makes the curve linear.
void test_bezier_gain_and_cartesian_path() {
    const std::vector<CartesianSubblock> still{{1920, 0, {{0, 32767, 0}}}};
    // Gain ticks [0, 150), [150, 850), [850, 1280) at 32 kHz: samples [0, 225), [225, 1275), [1275, 1920).
    const std::vector<GainSubblock> gains{
        {150, 0, 0}, {700, 2, -18 * 256, 0, 6 * 256, 64}, {430, 4, 0, -6 * 256, -30 * 256, 0}};
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(curve_stream(gains, still), elements);
    const auto flat = decode(curve_stream({}, still), elements);
    CHECK(frames.size() == 4 && flat.size() == 4 && !frames[0].elements[0].position->subblocks.empty());
    // Each frame carries the subblocks overlapping it.
    const std::size_t overlapping[]{2, 1, 2, 1};
    for (std::size_t u = 0; u < 4; ++u) CHECK(frames[u].elements[0].mix_gain.subblocks.size() == overlapping[u]);
    const auto& bezier = frames[1].elements[0].mix_gain.subblocks[0];
    CHECK(bezier.animation == IamfAnimation::bezier && bezier.begin_sample == 225 && bezier.end_sample == 1275 &&
          bezier.values[0][0].control_sample == 487 && bezier.values[0][0].control == 6);
    // INTER_BEZIER starts where the Bezier ended; relative time 0 ignores the control point.
    const auto& last = frames[3].elements[0].mix_gain.subblocks[0];
    CHECK(last.animation == IamfAnimation::bezier && last.begin_sample == 1275 && last.end_sample == 1920 &&
          last.values[0][0].start == 0 && last.values[0][0].end == -6 && last.values[0][0].control_relative_time == 0 &&
          last.values[0][0].control_sample == 1275);
    auto gain_db = [](double n) {
        if (n < 225) return 0.0;
        if (n < 1275) return bezier_at(225, 487, 1275, -18, 6, 0, n);
        return -6.0 * (n - 1275) / (1920 - 1275);
    };
    OarDiagnostic d;
    auto r = OarRenderer::create({OarTarget::stereo, 48000, frame}, elements, d);
    auto reference = OarRenderer::create({OarTarget::stereo, 48000, frame}, elements, d);
    CHECK(r && reference);
    const auto out = render_all(*r, frames), base = render_all(*reference, flat);
    double largest = 0;
    for (std::size_t c = 0; c < 2; ++c)
        for (std::size_t n = 0; n < out[c].size(); ++n) {
            const double expected = base[c][n] * std::pow(10.0, gain_db(double(n)) / 20);
            largest = std::max(largest, std::abs(out[c][n] - expected));
        }
    CHECK(largest < 2e-6);

    // Position ticks at 48 kHz: STEP to 300, INTER_BEZIER to 1500 with a
    // control point and relative time per coordinate, INTER_LINEAR to 1920.
    const std::vector<CartesianSubblock> path{
        {300, 0, {{0, 32767, 0}}},
        {1200, 4, {{32767, 0, 16000}}, {{32767, 32767, 0}}, {{128, 200, 1}}},
        {420, 3, {{-20000, 20000, 0}}}};
    const auto moving = decode(curve_stream({}, path), elements);
    std::vector<IamfSubblock> p;
    for (const auto& f : moving)
        for (const auto& b : f.elements[0].position->subblocks)
            if (p.empty() || b.begin_sample != p.back().begin_sample) p.push_back(b);
    CHECK(moving[0].elements[0].position->type == IamfParameterType::cartesian && p.size() == 3);
    CHECK(p[1].animation == IamfAnimation::bezier && p[1].begin_sample == 300 && p[1].end_sample == 1500);
    // round(1200 * 128 / 256) = 600, round(1200 * 200 / 256) = 938, round(1200 / 256) = 5.
    CHECK(p[1].values[0][0].control_sample == 900 && p[1].values[0][1].control_sample == 1238 &&
          p[1].values[0][2].control_sample == 305);
    CHECK(p[1].values[0][0].start == 0 && p[1].values[0][1].start == 1 && p[1].values[0][0].end == 1 &&
          std::abs(p[1].values[0][2].end - 16000 / 32767.0) < 1e-7 && p[1].values[0][1].control == 1);
    auto position = [&](double n) {
        std::array<double, 3> xyz{};
        for (int c = 0; c < 3; ++c) {
            const auto& v = p[1].values[0][c];
            const auto& w = p[2].values[0][c];
            const double nc[]{900, 1238, 305};
            xyz[c] = n < 300    ? p[0].values[0][c].start
                     : n < 1500 ? bezier_at(300, nc[c], 1500, v.start, v.control, v.end, n)
                                : w.start + (w.end - w.start) * (n - 1500) / 420;
        }
        return xyz;
    };
    for (std::uint32_t unit : {1u, 32u, 480u}) {
        // The same frames with the path replaced by steps at each update's first sample.
        auto stepped = moving;
        for (auto& f : stepped) {
            auto& subblocks = f.elements[0].position->subblocks;
            subblocks.clear();
            for (std::int64_t n = f.info.start_sample; n < f.info.start_sample + frame; n += unit) {
                IamfSubblock s;
                s.begin_sample = s.block_start_sample = n;
                s.end_sample = n + unit;
                s.duration_ticks = unit;
                s.count = 1;
                const auto xyz = position(double(n));
                for (int c = 0; c < 3; ++c) s.values[0][c] = {xyz[c], xyz[c], 0, 0, n};
                subblocks.push_back(s);
            }
        }
        auto curved = OarRenderer::create({OarTarget::surround_5_1_4, 48000, frame, unit}, elements, d);
        auto steps = OarRenderer::create({OarTarget::surround_5_1_4, 48000, frame, unit}, elements, d);
        CHECK(curved && steps);
        const auto a = render_all(*curved, moving), b = render_all(*steps, stepped);
        double difference = 0, energy = 0;
        for (std::size_t c = 0; c < a.size(); ++c)
            for (std::size_t n = 0; n < a[c].size(); ++n) {
                difference = std::max(difference, double(std::abs(a[c][n] - b[c][n])));
                energy += double(a[c][n]) * a[c][n];
            }
        CHECK(difference < 1e-6 && energy > 1);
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
        test_bezier_gain_and_cartesian_path();
#ifdef OOA_TEST_EAR_RENDERER
        test_oar_against_libear();
#endif
    } catch (const std::exception& error) {
        std::cerr << "iamf/oar pipeline test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
