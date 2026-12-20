// SPDX-License-Identifier: Apache-2.0
#include "ooa/renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <stdexcept>

namespace {
using namespace ooa;
constexpr double half = std::numbers::sqrt2 / 2;
constexpr double pi = std::numbers::pi;
constexpr ElementId element{41};

auto renderer(SpeakerLayout target, EarRendererOptions options = {.adm_allocentric_direct = true}) {
    // Expected gains below are in preset order. Give the host reversed planes.
    std::ranges::reverse(target);
    auto setup = EarRenderer::create(std::move(target), 48000, 3, options);
    if (!setup.renderer) throw std::runtime_error("DirectSpeakers renderer setup");
    return std::move(setup.renderer);
}

auto frame(AdmDirectSpeaker source) {
    source.signal = SignalId{19};
    source.gain_ramp = AdmGainRamp{-1, 2, .25, 1};
    const auto result = SceneFrame::create({{3, 48000, -1, 4, {}},
        {{source.signal, {1.f, -.75f, .5f, -.25f}}}, {{element, std::move(source)}}, {}});
    if (!result) throw std::runtime_error("DirectSpeakers input frame");
    return result.frame;
}

void expect(EarRenderer& target, const AdmDirectSpeaker& source, std::initializer_list<double> gains,
            const char* description) {
    target.reset(3);
    const auto output = target.process(*frame(source));
    if (!output.audio || output.audio->planes.size() != gains.size()) throw std::runtime_error(description);
    constexpr double scaled[]{.25, -.375, .375, -.25};
    for (std::size_t c = 0; c < gains.size(); ++c) {
        const auto& plane = output.audio->planes[gains.size() - 1 - c];
        if (plane.size() != std::size(scaled)) throw std::runtime_error(description);
        for (std::size_t n = 0; n < plane.size(); ++n) {
            const double expected = scaled[n] * gains.begin()[c];
            if (!(std::abs(plane[n] - expected) < 5e-8)) {
                std::fprintf(stderr, "channel %zu sample %zu: %.12g, expected %.12g\n", c, n, plane[n], expected);
                throw std::runtime_error(description);
            }
        }
    }
}

void labels_and_packs() {
    auto five = renderer(make_layout(LayoutPreset::surround_5_1));
    auto stereo = renderer(make_layout(LayoutPreset::stereo));
    AdmDirectSpeaker s;
    s.cartesian = CartesianPosition{-1, 1, 0};
    s.speaker_labels = {"urn:itu:bs:2051::speaker:M+000", "urn:itu:bs:2051:12:speaker:M-030", "M+110"};
    expect(*five, s, {0, 1, 0, 0, 0, 0}, "first matching BS.2051 label");
    s.speaker_labels.emplace_back("urn:itu:bs:2051:0:speaker:LFER");
    expect(*five, s, {0, 0, 0, 1, 0, 0}, "LFE classification includes later labels");
    expect(*stereo, s, {0, 0}, "no LFE output");
    s.speaker_labels = {"urn:itu:bs:2051:0:speaker:LFEL"};
    s.common_pack_id = "AP_00010007";
    expect(*five, s, {0, 0, 0, half, 0, 0}, "two-LFE common pack downmix");
    s.speaker_labels = {"urn:itu:bs:2051:0:speaker:M-090"};
    s.common_pack_id = "AP_00010009";
    s.low_pass = 120;
    expect(*five, s, {0, std::sqrt(1.0 / 3), 0, 0, 0, std::sqrt(2.0 / 3)}, "Table 16 before LFE metadata");
    s.low_pass.reset();
    for (const auto* id : {"AP_0001000f", "AP_0001000F"}) {
        s.common_pack_id = id;
        expect(*five, s, {0, half, 0, 0, 0, half}, "0+7+0 side pair mapping");
    }
    s.common_pack_id = "AP_00010006";
    expect(*five, s, {1, 0, 0, 0, 0, 0}, "unlisted pack takes position fallback");
    s.common_pack_id = "AP_00010009";
    s.speaker_labels = {"T+000"};
    expect(*stereo, s, {.5, .5}, "top downmix retains table attenuation");
    auto high = renderer(make_layout(LayoutPreset::itu_2_5_0));
    expect(*high, s, {0, 0, 0, 0, .5, .5, .5, .5}, "top to upper fronts and middle surrounds");
    s.speaker_labels.clear();
    five->reset(3);
    const auto failure = five->process(*frame(s));
    if (failure.audio || failure.error != RenderError::unsupported_adm_direct_speaker || failure.element != element)
        throw std::runtime_error("missing common pack label");
}

void frequency() {
    auto five = renderer(make_layout(LayoutPreset::surround_5_1));
    AdmDirectSpeaker s;
    s.cartesian = CartesianPosition{-1, 1, 0};
    s.low_pass = 120;
    expect(*five, s, {0, 0, 0, 1, 0, 0}, "BS.2127-1 section 6.3 inclusive threshold");
    s.high_pass = 20;
    expect(*five, s, {1, 0, 0, 0, 0, 0}, "band-pass metadata");
    s.high_pass.reset();
    s.low_pass = std::nextafter(120.0, 121.0);
    expect(*five, s, {1, 0, 0, 0, 0, 0}, "above the LFE threshold");
    s.cartesian.reset();
    s.position = {30, 0, 1};
    expect(*five, s, {0, 0, 0, 1, 0, 0}, "polar path retains the libear frequency rule");
}

void bounds() {
    auto five = renderer(make_layout(LayoutPreset::surround_5_1));
    AdmDirectSpeaker s;
    s.cartesian = CartesianPosition{};
    expect(*five, s, {0, 0, half, 0, .5, .5}, "room centre has a Cartesian fallback");
    s.cartesian = CartesianPosition{-.25, 1, 0};
    s.x_min = -1 + 1e-5;
    expect(*five, s, {1, 0, 0, 0, 0, 0}, "inclusive tolerance and implicit upper bound");
    s.x_min = std::nextafter(*s.x_min, 0.0);
    expect(*five, s, {std::sin(pi / 8), 0, std::cos(pi / 8), 0, 0, 0}, "outside tolerance");
    // The distance difference is about 5.4e-6, the squared difference is 1.2e-5.
    const double x = -.500006;
    s.cartesian = CartesianPosition{x, 0, 0};
    s.x_min = -1;
    s.x_max = 0;
    s.y_max = 1;
    expect(*five, s, {-half * std::sin(x * pi / 2), 0, half * std::cos(x * pi / 2), 0,
                      half * std::cos((x + 1) * pi / 4), half * std::sin((x + 1) * pi / 4)},
           "non-unique nearest speaker uses Cartesian panning");
    s.cartesian->x = -.500012;
    expect(*five, s, {1, 0, 0, 0, 0, 0}, "unique nearest speaker");
    s.cartesian->x = std::numeric_limits<double>::max();
    s.x_max = 1;
    expect(*five, s, {0, 1, 0, 0, 0, 0}, "distance ordering with a far nominal point");
}

void screen_edges() {
    using enum AdmScreenEdge;
    auto target = make_layout(LayoutPreset::surround_7_1_2_top_side);
    target.resize(8);
    using enum SpeakerRole;
    for (auto [role, az] : {std::pair{top_front_left, 30.}, {top_front_right, -30.},
                            {top_rear_left, 135.}, {top_rear_right, -135.}})
        target.push_back({role, PolarPosition{az, 30, 1}, 0});
    auto high = renderer(target, {.screen = AdmPolarScreen{1, 0, 0, 1, 60}, .adm_allocentric_direct = true});
    AdmDirectSpeaker s;
    s.cartesian = CartesianPosition{1, 1, 0};
    s.screen_edge_lock = {left, top};
    // Screen corner (30°, 30°) becomes (20°, 30°) with U+045.
    // In the 0..30° sector the tangent law gives the X balance.
    const double x = -2 / pi * std::atan2(std::sin(pi / 9), std::sin(pi / 18));
    const double angle = (1 + x) * pi / 4;
    expect(*high, s, {0, 0, 0, 0, 0, 0, 0, 0, std::cos(angle), std::sin(angle), 0, 0},
           "upper front screen compensation");
    auto off = renderer(target, {.screen = std::nullopt, .adm_allocentric_direct = true});
    expect(*off, s, {0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, "screen disabled");
    s.screen_edge_lock = {left, none};
    s.x_min = 0;
    s.x_max = 1;
    expect(*high, s, {0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0}, "explicit screen bounds stay absolute");
}
} // namespace

int main() {
    try {
        labels_and_packs();
        frequency();
        bounds();
        screen_edges();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
