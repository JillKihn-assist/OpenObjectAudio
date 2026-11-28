// SPDX-License-Identifier: Apache-2.0
#include "ooa/renderer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {
using namespace ooa;
constexpr SignalId voice{81}, drum{17};
constexpr ElementId singer{19}, kit{52};

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void close(double actual, double expected, double tolerance, const char* message) {
    if (!(std::abs(actual - expected) <= tolerance)) throw std::runtime_error(message);
}
std::unique_ptr<EarRenderer> renderer(const SpeakerLayout& layout) {
    auto setup = EarRenderer::create(layout, 48000, 7);
    check(setup.error == RenderError::none && setup.renderer != nullptr, "renderer setup");
    return std::move(setup.renderer);
}
auto frame(const SceneFrameData& data) {
    auto result = SceneFrame::create(data);
    check(static_cast<bool>(result), "validated test scene");
    return result.frame;
}
RenderedAudio render(EarRenderer& renderer, const SceneFrameData& data) {
    auto result = renderer.process(*frame(data));
    check(result.error == RenderError::none && result.audio.has_value(), "worker render");
    return std::move(*result.audio);
}
void rejects(EarRenderer& renderer, const SceneFrameData& data, RenderError expected) {
    auto result = renderer.process(*frame(data));
    check(result.error == expected && !result.audio, "typed render failure without output");
}

SceneFrameData point(std::int64_t start, std::uint32_t count, ObjectMotion motion) {
    return {{7, 48000, start, count, {}}, {{voice, std::vector<float>(count, 1.0f)}},
            {{singer, MonoObject{voice, std::move(motion), {}}}}, {}};
}

void identities() {
    for (auto preset : {LayoutPreset::stereo, LayoutPreset::surround_5_1,
                        LayoutPreset::itu_2_5_0, LayoutPreset::surround_5_1_2_top_side,
                        LayoutPreset::surround_7_1_2_top_side}) {
        const auto source = make_layout(preset);
        auto target = source;
        std::rotate(target.begin(), target.begin() + 1, target.end());
        auto session = renderer(target);
        check(session->supports_objects(), "qualified output topology");
        SceneFrameData data;
        data.info = {7, 48000, -12, 5, {1,4}};
        DirectSpeakers bed;
        for (std::size_t i = source.size(); i-- > 0;) {
            SignalId id{101 + 17*i};
            bed.layout.push_back({source[i].role, {}, 0});
            bed.signals.push_back(id);
            data.planes.push_back({id, std::vector<float>(5, static_cast<float>(i + 1))});
        }
        std::reverse(data.planes.begin(), data.planes.end());
        data.elements.push_back({kit, std::move(bed)});
        auto output = render(*session, data);
        session.reset();
        check(output.info.start_sample == -12 && output.info.epoch == 7 &&
              output.info.sample_rate == 48000 && output.info.sample_count == 5 &&
              output.info.codec_valid.begin == 1 && output.info.codec_valid.end == 4,
              "owned media mapping and trim");
        check(output.planes.size() == source.size(), "real output planes");
        for (std::size_t i = 0; i < target.size(); ++i) {
            const float expected = static_cast<float>((i + 1) % target.size() + 1);
            check(output.layout[i].role == target[i].role &&
                  output.planes[i] == std::vector<float>(5, expected), "bed route by identity");
        }
    }
}

void bed_surround_reference() {
    using Role = SpeakerRole;
    const auto surround = make_layout(LayoutPreset::surround_5_1)[4];
    const auto side = make_layout(LayoutPreset::surround_7_1_2_top_side)[4];
    auto session = renderer({surround, side});
    SceneFrameData data;
    data.info = {7, 48000, 0, 2, {}};
    data.planes = {{voice, {.5f, -.25f}}, {drum, {1, .125f}}};
    data.elements = {{singer, DirectSpeakers{{{Role::surround_left, {}, 0}}, {voice}, SurroundReference::side_pair}},
                     {kit, DirectSpeakers{{{Role::surround_left, {}, 0}}, {drum}}}};
    auto output = render(*session, data);
    check(output.planes[0] == data.planes[1].samples && output.planes[1] == data.planes[0].samples,
          "each bed resolves its own native surround reference");
}

void python_ear_reference() {
    // Complete, delay-aligned ObjectRenderer PCM for these two tracks and
    // three four-sample ADM blocks. Python EAR 5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3,
    // BS.2051 2+5+0, direct point objects, 48 kHz, reference delay 767.
    constexpr double expected[][8] = {
        {0.8, 0.06000000089, 0, 0, 0, 0, 0, 0},
        {-0.6, 0.15, 0, 0, 0, 0, 0, 0},
        {0.1, -0.075, 0, 0, 0, 0, 0, 0},
        {0.8, -0.3, 0, 0, 0, 0, 0, 0},
        {0.3200000048, -0.2400000036, 0, 0, 0, 0, 0, 0},
        {0.4473557648, 0.1610818895, 0, 0, 0.04770551264, 0.07484725431, 0.03343884791, 0.003171595412},
        {-0.2700824315, 0.02044828832, 0, 0, 0.02726029381, -0.1995926732, 0.0191079137, -0.008457587556},
        {0.1373145427, 0.02473868339, 0, 0, 0.06133566259, 0.04677953209, 0.04299280689, 0.001982247054},
        {0.1996702931, 0.02387927997, 0, 0, 0.1090411752, 0.4989816756, 0.0764316548, 0.02114396857},
        {-0.2246290854, -0.0265167245, 0, 0, -0.1241912964, -0.1508846527, -0.1384518826, -0.02413210449},
        {0.2495878627, 0.0758524568, 0, 0, 0.138733421, 0.2383488391, 0.1794855985, 0.03438257398},
        {0.03119848284, 0.02934014436, 0, 0, 0.02250957999, 0.1126525426, 0.2008210212, 0.07418919796},
    };
    AdmPolarState a{30,0,1,.8}, b{-105,15,1,.5}, c{15,35,1,.9};
    AdmPolarState d{-30,0,1,.3}, e{50,10,1,.6}, f{-90,0,1,.4};
    SceneFrameData data;
    data.info = {7, 48000, 0, 12, {}};
    data.planes = {{drum, {.2f,.5f,-.25f,-1,-.8f,.7f,.2f,.3f,.4f,-.6f,1,.25f}},
                   {voice, {1,-.75f,.125f,1,.4f,.6f,-.8f,.125f,1,-.25f,.2f,.3f}}};
    data.elements = {{singer, MonoObject{voice, AdmPolarRamp{0,0,a,a},
                                         {AdmPolarRamp{4,8,a,b}, AdmPolarRamp{8,12,b,c}}}},
                     {kit, MonoObject{drum, AdmPolarRamp{0,0,d,d},
                                      {AdmPolarRamp{4,8,d,e}, AdmPolarRamp{8,12,e,f}}}}};
    auto target = make_layout(LayoutPreset::itu_2_5_0);
    std::reverse(target.begin(), target.end());
    auto session = renderer(target);
    auto whole = render(*session, data);
    for (std::size_t i = 0; i < std::size(expected); ++i)
        for (std::size_t ch = 0; ch < target.size(); ++ch)
            close(whole.planes[ch][i], expected[i][7-ch], 2e-7, "complete Python EAR PCM");
}

void motion_and_updates() {
    auto session = renderer(make_layout(LayoutPreset::surround_5_1));
    constexpr auto origin = std::numeric_limits<std::int64_t>::max() - 32;
    auto left = *to_cartesian({30,0,4}), right = *to_cartesian({-30,0,4});
    PhysicalRamp motion{origin, origin+4, {left,1}, {right,.5}};
    auto physical = point(origin, 5, motion);
    auto direct = render(*session, physical);
    close(direct.planes[0][0], 1, 1e-6, "physical left unit gain at distance four");
    close(direct.planes[2][2], .75, 1e-6, "Cartesian midpoint passes centre");
    close(direct.planes[1][4], .5, 1e-6, "physical right target gain held");
    session->reset(7);
    AdmPolarState a{30,0,1,1}, b{-30,0,1,.5}, c{0,0,1,2};
    auto adm = point(origin, 8, AdmPolarRamp{origin, origin+4, a, b});
    auto& obj = std::get<MonoObject>(adm.elements.front().content);
    obj.updates = {AdmPolarRamp{origin+5, origin+5, b, c}};
    auto actual = render(*session, adm);
    close(actual.planes[0][2], .5, 1e-6, "ADM interpolates left speaker gain");
    close(actual.planes[1][2], .25, 1e-6, "ADM interpolates right speaker gain");
    close(actual.planes[2][2], 0, 1e-6, "ADM path at midpoint");
    for (std::size_t i = 4; i < 8; ++i)
        close(actual.planes[2][i], i < 5 ? 0 : 2, 1e-6, "sample-exact update following hold");
}

void split_equivalence() {
    auto session = renderer(make_layout(LayoutPreset::surround_7_1_2_top_side));
    constexpr auto low = std::numeric_limits<std::int64_t>::min();
    constexpr auto high = std::numeric_limits<std::int64_t>::max();
    const AdmPolarState a{27,5,1,.65}, b{-101,32,1,.43};
    const auto verify = [&](const ObjectMotion& motion, std::int64_t start) {
        session->reset(7);
        auto whole = render(*session, point(start, 27, motion));
        session->reset(7);
        std::uint32_t offset{};
        for (const std::uint32_t count : {1,3,8,1,14}) {
            auto part = render(*session, point(start+offset, count, motion));
            for (std::size_t c = 0; c < part.planes.size(); ++c)
                check(std::equal(part.planes[c].begin(), part.planes[c].end(),
                                 whole.planes[c].begin()+offset), "sample-identical ramp partition");
            offset += count;
        }
    };
    verify(AdmPolarRamp{low+40, low+78, a, b}, low+52);
    verify(AdmPolarRamp{high-40, high-1, a, b}, high-35);
    verify(AdmPolarRamp{low, high, a, b}, -9); // Crosses a libear local window.
    verify(AdmPolarRamp{low, low+(1<<25), a, b}, low+(1<<24)-11);
    verify(PhysicalRamp{low+40,low+70,{{-2,1,1},.34},{{1,2,0},.81}}, low+54);
    session->reset(7);
    auto mid = render(*session, point(-1, 3, AdmPolarRamp{low, high, {30,0,1,1}, {-30,0,1,1}}));
    close(mid.planes[0][1], .5, 1e-6, "full signed media range midpoint left");
    close(mid.planes[1][1], .5, 1e-6, "full signed media range midpoint right");
}

void speaker_geometry() {
    for (auto preset : {LayoutPreset::surround_5_1, LayoutPreset::itu_2_5_0,
                        LayoutPreset::surround_5_1_2_top_side, LayoutPreset::surround_7_1_2_top_side}) {
        auto target = make_layout(preset);
        std::reverse(target.begin(), target.end());
        auto session = renderer(target);
        for (std::size_t i = 0; i < target.size(); ++i) {
            if (!target[i].position) continue;
            auto pos = *target[i].position;
            auto n = static_cast<std::int64_t>(i);
            AdmPolarState state{pos.azimuth,pos.elevation,1,.75};
            session->reset(7);
            auto audio = render(*session, point(n, 1, AdmPolarRamp{n,n,state,state}));
            for (std::size_t c = 0; c < target.size(); ++c)
                close(audio.planes[c][0], c == i ? .75 : 0, 1e-6, "object at each real speaker");
        }
    }
    const AdmPolarState high_side{90,30,1,1};
    auto source = point(0,1,AdmPolarRamp{0,0,high_side,high_side});
    auto front = render(*renderer(make_layout(LayoutPreset::itu_2_5_0)), source);
    auto side = render(*renderer(make_layout(LayoutPreset::surround_5_1_2_top_side)), source);
    close(front.planes[4][0], .947801, 1e-6, "front geometry routes side point to surround");
    close(side.planes[6][0], 1, 1e-6, "side geometry places side point overhead");
    auto adjusted = make_layout(LayoutPreset::surround_5_1);
    adjusted[4].position = PolarPosition{118,10,2.5};
    auto session = renderer(adjusted);
    AdmPolarState installed{118,10,1,1};
    auto placed = render(*session, point(0, 1, AdmPolarRamp{0,0,installed,installed}));
    close(placed.planes[4][0], 1, 1e-6, "panner consumes real installation direction");
}

void lifecycle() {
    auto target = make_layout(LayoutPreset::stereo);
    check(EarRenderer::create({}, 48000, 7).error == RenderError::invalid_layout, "invalid target");
    check(EarRenderer::create(target, 0, 7).error == RenderError::invalid_sample_rate, "invalid rate");
    auto session = renderer(target);
    AdmPolarState left{30,0,1,.5}, right{-30,0,1,1};
    auto data = point(0, 2, AdmPolarRamp{0,0,left,left});
    // The bed and the first object deliberately share a signal.
    data.elements.push_back({kit, DirectSpeakers{{{SpeakerRole::front_right, {}, 0}}, {voice}}});
    auto original = render(*session, data);
    close(original.planes[0][0], .5, 1e-6, "object and bed first plane");
    close(original.planes[1][0], 1, 1e-6, "object and bed shared signal");
    rejects(*session, data, RenderError::discontinuity);
    data.info.start_sample = 3;
    rejects(*session, data, RenderError::discontinuity);
    data.info.start_sample = 2;
    data.info.epoch = 3;
    rejects(*session, data, RenderError::epoch_mismatch);
    data.info.epoch = 7;
    data.info.sample_rate = 44100;
    rejects(*session, data, RenderError::sample_rate_mismatch);
    data.info.sample_rate = 48000;
    auto& bed = std::get<DirectSpeakers>(data.elements.back().content);
    bed.layout[0].role = SpeakerRole::side_left;
    rejects(*session, data, RenderError::missing_speaker); // Late rejection after the first object.
    data.elements.clear();
    auto empty = render(*session, data);
    check(empty.planes == std::vector<std::vector<float>>(2,std::vector<float>(2)),
          "removed elements leave no stale contribution");
    auto introduced = point(4, 2, AdmPolarRamp{4,4,right,right});
    auto replay = render(*session, introduced);
    close(replay.planes[0][0], 0, 1e-6, "reintroduced element has fresh left gain");
    close(replay.planes[1][0], 1, 1e-6, "reintroduced element points right");
    check(EarRenderer::latency_samples == 0 && replay.info.start_sample == 4,
          "zero-delay output time");
    session->drain();
    session->drain();
    rejects(*session, introduced, RenderError::drained);
    session->reset(9);
    introduced.info.epoch = 9;
    check(render(*session, introduced).planes == replay.planes, "reset replays owned samples");
}

void layout_admission_at_installed_speakers() {
    auto target = make_layout(LayoutPreset::surround_5_1_2_top_side);
    target[4].position->azimuth = 100;
    std::reverse(target.begin(), target.end());
    auto session = renderer(target);
    check(!session->supports_objects(), "upper speaker mapped to horizontal channels");
    AdmPolarState position{90,30,1,1};
    auto input = point(3, 1, AdmPolarRamp{3,3,position,position});
    rejects(*session, input, RenderError::unsupported_object_layout);
    input.elements = {{kit, DirectSpeakers{{{SpeakerRole::top_side_left,{},0}}, {voice}}}};
    auto bed = render(*session, input);
    for (std::size_t i = 0; i < target.size(); ++i)
        check(bed.planes[i][0] == (target[i].role == SpeakerRole::top_side_left ? 1 : 0),
              "same installation retains bed identity routing");
    target[3].position->azimuth = 101; // Left surround in reversed order.
    session = renderer(target);
    check(session->supports_objects(), "nearby installation reproduces its speaker directions");
}

void precise_ramp_samples() {
    auto session = renderer(make_layout(LayoutPreset::surround_5_1));
    PhysicalRamp crossing{0,48000,{{0,1,0},1},{{0,-2,0},1}};
    rejects(*session, point(16000, 1, crossing), RenderError::undefined_physical_direction);
    crossing.first.position.x = crossing.last.position.x = 1e-220;
    auto passing = render(*session, point(16000, 1, crossing));
    AdmPolarState side{-90,0,1,1};
    session->reset(7);
    auto reference = render(*session, point(0, 1, AdmPolarRamp{0,0,side,side}));
    check(passing.planes == reference.planes, "tiny genuine lateral offset defines direction");
    constexpr std::int64_t long_span = std::int64_t{1} << 54;
    PhysicalRamp approach{0,long_span,{{0,1,0},1},{{0,0,0},1}};
    session->reset(7);
    auto last = render(*session, point(long_span-1, 1, approach));
    close(last.planes[2][0], 1, 1e-6, "positive direction one sample before origin");
    constexpr int duration = 13103685;
    for (double gain : {1.0, static_cast<double>(duration)}) {
        AdmPolarRamp fade{0,duration,{0,0,1,gain},{0,0,1,0}};
        session->reset(7);
        constexpr auto count = 41;
        auto whole = render(*session, point(duration-count, count, fade));
        session->reset(7);
        int offset = 0;
        for (int n : {2,17,1,3,18}) {
            auto part = render(*session, point(duration-count+offset, n, fade));
            for (int i = 0; i < n; ++i) {
                const double expected = gain * (count-offset-i) / duration;
                close(part.planes[2][i], expected, expected*2e-7, "non-power-of-two fade tail");
                check(part.planes[2][i] == whole.planes[2][offset+i],
                      "identical samples across tail subwindow boundaries");
            }
            offset += n;
        }
    }
}

void fractional_ramp_samples() {
    auto session = renderer(make_layout(LayoutPreset::stereo));
    constexpr auto lo = std::numeric_limits<std::int64_t>::min();
    constexpr auto hi = std::numeric_limits<std::int64_t>::max();
    const AdmPolarState left{30,0,1,1}, right{-30,0,1,1};
    constexpr std::array pcm{.5f, -.75f, .25f, -1.f};
    // Independent Python EAR stereo gains at samples 1..4 for (.5, 2.5).
    // Apply the signed input to the two endpoint-gain sequences.
    constexpr float expected[][4]{{.375f, -.1875f, 0, 0}, {.125f, -.5625f, .25f, -1}};
    for (const auto origin : std::array<std::int64_t, 3>{lo, 0, hi - 5}) {
        const AdmPolarRamp ramp{origin + 1, origin + 3, left, right, {1, 2}, {1, 2}};
        const auto run = [&](std::uint32_t offset, std::uint32_t count) {
            auto scene = point(origin + 1 + offset, count, ramp);
            scene.planes[0].samples.assign(pcm.begin() + offset, pcm.begin() + offset + count);
            return render(*session, scene);
        };
        session->reset(7);
        const auto whole = run(0, 4);
        for (std::size_t c = 0; c < whole.planes.size(); ++c)
            for (std::size_t i = 0; i < pcm.size(); ++i)
                close(whole.planes[c][i], expected[c][i], 1e-6, "fractional signed PCM");

        const auto check_range = [&](const RenderedAudio& chunk, std::uint32_t offset) {
            for (std::size_t c = 0; c < chunk.planes.size(); ++c)
                check(std::equal(chunk.planes[c].begin(), chunk.planes[c].end(),
                                 whole.planes[c].begin() + offset),
                      "original fractional PCM survives reframing and seek");
        };
        for (const auto boundary : {1u, 2u, 3u}) {
            session->reset(7);
            check_range(run(0, boundary), 0);
            check_range(run(boundary, 4 - boundary), boundary);
        }
        session->reset(7);
        check_range(run(1, 2), 1);
    }

    session->reset(7);
    const AdmPolarRamp long_fade{lo, hi, left, right, {}, {1, 2}};
    const auto tail = render(*session, point(hi - 1, 1, long_fade));
    const auto residual = std::ldexp(1., -65);
    close(tail.planes[0][0], residual, residual * 2e-7, "fractional residual across full clock span");
    close(tail.planes[1][0], 1, 1e-6, "fractional final gain across full clock span");

    session->reset(7);
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    const AdmPolarRamp short_fade{0, 1, left, right, {1, 2}, {max - 1, max}};
    const auto short_tail = render(*session, point(0, 2, short_fade));
    const auto short_residual = std::ldexp(1., -63);
    close(short_tail.planes[0][0], short_residual, short_residual * 2e-7,
          "fractional endpoint complement remains positive");
    close(short_tail.planes[1][0], 1, 1e-6, "fractional endpoint nearly reached");
    close(short_tail.planes[0][1], 0, 1e-6, "fractional ramp holds final left gain");
    close(short_tail.planes[1][1], 1, 1e-6, "fractional ramp holds final right gain");
}

void admission() {
    auto target = make_layout(LayoutPreset::surround_5_1);
    auto session = renderer(target);
    auto motion = AdmPolarRamp{0,2,{30,0,1,1},{0,0,.5,1}};
    rejects(*session, point(0,2,motion), RenderError::unsupported_adm_distance);
    PhysicalRamp crossing{0,2,{{-1,0,0},1},{{1,0,0},1}};
    rejects(*session, point(0,2,crossing), RenderError::undefined_physical_direction);
    constexpr auto huge = std::numeric_limits<double>::max();
    auto overflow = point(0,2,AdmPolarRamp{0,0,{},{30,0,1,huge}});
    rejects(*session, overflow, RenderError::numeric_overflow);
    auto large = point(0,2,AdmPolarRamp{0,0,{},{30,0,1,2}});
    large.planes[0].samples[1] = std::numeric_limits<float>::max();
    rejects(*session, large, RenderError::numeric_overflow);
    auto unit = point(0,2,AdmPolarRamp{0,0,{},{30,0,1,1}});
    close(render(*session, unit).planes[0][0], 1, 1e-6, "retry same interval after rejected scene");
    target[4].position->azimuth = 50;
    auto adjusted = renderer(target);
    check(!adjusted->supports_objects(), "unqualified installation");
    rejects(*adjusted, unit, RenderError::unsupported_object_layout);
    auto upper = make_layout(LayoutPreset::itu_2_5_0);
    auto source = unit;
    source.elements = {{kit, DirectSpeakers{upper, std::vector<SignalId>(upper.size(), voice)}}};
    auto top_side = renderer(make_layout(LayoutPreset::surround_5_1_2_top_side));
    rejects(*top_side, source, RenderError::missing_speaker);
    auto seven = make_layout(LayoutPreset::surround_7_1_2_top_side);
    seven.resize(8);
    auto side_and_rear = renderer(seven);
    rejects(*side_and_rear, source, RenderError::missing_speaker);
    SpeakerLayout custom{{SpeakerRole::custom,PolarPosition{45,0,1},2},
                         {SpeakerRole::lfe2,{},0},{SpeakerRole::custom,PolarPosition{-45,0,1},3}};
    auto native = renderer(custom);
    unit.elements = {{singer, DirectSpeakers{{{SpeakerRole::custom,PolarPosition{20,0,2},3},
                                    {SpeakerRole::lfe2,{},0}}, {voice,drum}}}};
    unit.planes.push_back({drum,{.5f,-.5f}});
    auto bed = render(*native, unit);
    check(bed.planes == std::vector<std::vector<float>>{{0,0},{.5f,-.5f},{1,1}},
          "matching custom and second LFE routed separately by identity");
}
} // namespace

int main() {
    try {
        identities();
        bed_surround_reference();
        python_ear_reference();
        motion_and_updates();
        split_equivalence();
        speaker_geometry();
        lifecycle();
        admission();
        layout_admission_at_installed_speakers();
        precise_ramp_samples();
        fractional_ramp_samples();
        std::cout << "Known-scene renderer PCM, timing, geometry and lifecycle passed\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
