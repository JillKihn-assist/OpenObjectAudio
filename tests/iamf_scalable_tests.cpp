// SPDX-License-Identifier: Apache-2.0
// Scalable channel elements (IAMF sections 3.6.2 and 7.2) decoded by the
// adapter from streams down-mixed here by the encoder rules of Annex A2
// (fixtures/iamf_scalable.hpp): the layer libiamf reconstructs for each
// playback layout, against the de-mixer of section 7.2.2 computed here from
// the transmitted channels, with output gains and recon gains, and the
// highest layer against the source itself.
#include "fixtures/iamf_scalable.hpp"
#include "ooa/iamf_reader.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <variant>

using namespace ooa;
namespace sc = iamf_scalable;
using iamf_fixture::Bytes;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr);                        \
    } while (false)

namespace {

std::vector<IamfFrame> decode(const Bytes& bytes, IamfReaderConfig config, std::vector<IamfElementInfo>& elements) {
    IamfReader reader(config);
    auto status = reader.push(bytes);
    CHECK(status == IamfStatus::ok || status == IamfStatus::need_input);
    status = reader.finish();
    CHECK(status == IamfStatus::ok || status == IamfStatus::end_of_stream);
    std::vector<IamfFrame> frames;
    while (auto f = reader.pop()) frames.push_back(std::move(*f));
    elements = reader.elements();
    return frames;
}

// The de-mixer of section 7.2.2 for output layer `layer` (1 stereo, 2 3.1.2,
// 3 5.1.2, 4 7.1.4) of one unit: the output gains f1 and f2 of layers 1 and 2
// scale their mixed channels when a higher layer is output (section 7.2),
// then S2to3, S3to5, S5to7, TF2toT2 and T2to4 with the unit's parameters.
// Channels in libiamf's output order for the layer's layout.
std::vector<std::vector<double>> demix(const sc::Unit& u, unsigned layer, double f1, double f2) {
    const auto m = sc::mode(u.mode);
    const double w = sc::weight(u.w_index);
    std::vector<std::vector<double>> out;
    auto plane = [&](auto value) {
        std::vector<double> p(sc::frame);
        for (unsigned n = 0; n < sc::frame; ++n) p[n] = value(n);
        out.push_back(std::move(p));
    };
    if (layer == 1) {
        out = {u.l2, u.r2};
        return out;
    }
    auto l3 = [&](unsigned n) { return u.l2[n] * f1 - 0.707 * u.c[n]; };
    auto r3 = [&](unsigned n) { return u.r2[n] * f1 - 0.707 * u.c[n]; };
    if (layer == 2) {
        plane(l3);
        plane(r3);
        out.push_back(u.c);
        out.push_back(u.lfe);
        out.push_back(u.ltf3);
        out.push_back(u.rtf3);
        return out;
    }
    auto ls5 = [&](unsigned n) { return (l3(n) - u.l5[n]) / m.delta; };
    auto rs5 = [&](unsigned n) { return (r3(n) - u.r5[n]) / m.delta; };
    auto ltf2 = [&](unsigned n) { return u.ltf3[n] * f2 - w * (l3(n) - u.l5[n]); };
    auto rtf2 = [&](unsigned n) { return u.rtf3[n] * f2 - w * (r3(n) - u.r5[n]); };
    out = {u.l5, u.r5, u.c, u.lfe};
    if (layer == 3) {
        plane(ls5);
        plane(rs5);
        plane(ltf2);
        plane(rtf2);
        return out;
    }
    out.push_back(u.lss);
    out.push_back(u.rss);
    plane([&](unsigned n) { return (ls5(n) - m.alpha * u.lss[n]) / m.beta; });
    plane([&](unsigned n) { return (rs5(n) - m.alpha * u.rss[n]) / m.beta; });
    out.push_back(u.ltf4);
    out.push_back(u.rtf4);
    plane([&](unsigned n) { return (ltf2(n) - u.ltf4[n]) / m.gamma; });
    plane([&](unsigned n) { return (rtf2(n) - u.rtf4[n]) / m.gamma; });
    return out;
}

double largest_difference(const IamfElementFrame& e, const std::vector<std::vector<double>>& expected) {
    CHECK(e.planes.size() == expected.size());
    double largest = 0;
    for (std::size_t c = 0; c < expected.size(); ++c)
        for (unsigned n = 0; n < sc::frame; ++n)
            largest = std::max(largest, std::abs(double(e.planes[c].samples[n]) - expected[c][n]));
    return largest;
}

std::vector<SpeakerRole> roles(const IamfFrame& f) {
    CHECK(f.scene);
    std::vector<SpeakerRole> out;
    for (const auto& s : std::get<DirectSpeakers>(f.scene->data().elements.at(0).content).layout) out.push_back(s.role);
    return out;
}

// Units with dmixp_mode 4, 5, 6, 4, 0 and 1 (w_idx 1, 2, 3, 4, 3, 2), +3 dB
// of output gain on L2/R2 and +2 dB on Ltf3/Rtf3. The playback layout picks
// the layer (section 7.2): stereo, 3.1.2, 5.1.2 and 7.1.4 give their own
// layer; 5.1, which no layer has, the first layer of more channels, 5.1.2;
// without a playback layout the highest. Each layer equals the de-mixer
// computed here, binds as the named bed of its layout, and the highest
// layer gives back the source.
void each_layer_for_its_playback_layout() {
    const auto s = sc::chain({.stereo_gain_q78 = 3 * 256, .top_gain_q78 = 2 * 256});
    const double f1 = std::pow(10.0, 3.0 / 20), f2 = std::pow(10.0, 2.0 / 20);
    CHECK(!iamf_presentation_support(s.bytes));
    using enum SpeakerRole;
    const std::vector<SpeakerRole> stereo{front_left, front_right};
    const std::vector<SpeakerRole> l312{front_left, front_right, centre, lfe, top_front_left, top_front_right};
    const std::vector<SpeakerRole> l512{front_left, front_right, centre, lfe, surround_left, surround_right,
                                        top_front_left, top_front_right};
    const std::vector<SpeakerRole> l714{front_left, front_right, centre, lfe, side_left, side_right, rear_left,
                                        rear_right, top_front_left, top_front_right, top_rear_left, top_rear_right};
    struct Case {
        std::optional<std::uint32_t> playback; // IAMF sound_system
        unsigned layer, layout;
        const std::vector<SpeakerRole>* roles;
    };
    for (const auto& c : {Case{0, 1, 1, &stereo}, Case{11, 2, 8, &l312}, Case{2, 3, 3, &l512}, Case{1, 3, 3, &l512},
                          Case{9, 4, 7, &l714}, Case{std::nullopt, 4, 7, &l714}}) {
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(s.bytes, {.playback_sound_system = c.playback}, elements);
        CHECK(elements.size() == 1 && elements[0].loudspeaker_layout == c.layout &&
              elements[0].channels == c.roles->size());
        CHECK(frames.size() == s.units.size());
        double largest = 0, round_trip = 0;
        for (std::size_t k = 0; k < frames.size(); ++k) {
            const auto& e = frames[k].elements.at(0);
            largest = std::max(largest, largest_difference(e, demix(s.units[k], c.layer, f1, f2)));
            CHECK(roles(frames[k]) == *c.roles);
            if (c.layer == 4) {
                std::vector<std::vector<double>> source(s.units[k].source.begin(), s.units[k].source.end());
                round_trip = std::max(round_trip, largest_difference(e, source));
            }
        }
        CHECK(largest < 1e-5 && round_trip < 1e-5);
    }
    // A playback layout that is no IAMF sound system is refused.
    IamfReader reader({.playback_sound_system = 15});
    auto status = reader.push(s.bytes);
    if (status == IamfStatus::ok || status == IamfStatus::need_input) status = reader.finish();
    CHECK(status == IamfStatus::unsupported &&
          reader.diagnostic().message == "playback sound_system 15 is not an IAMF sound system");
}

// Recon gains of the 7.1.4 layer on its de-mixed Lrs, Rrs, Ltb and Rtb
// (section 7.2.3): each channel is scaled by the gain smoothed over the
// frames, MA(k) = 2/(N+1) recon_gain(k)/255 + (1 - 2/(N+1)) MA(k-1) with
// N = 7 and MA before the first frame 1, cross-faded from MA(k-1) to MA(k)
// over the first olen = frame/16 samples by the halves of a Hanning window
// of 2 olen samples; the other channels are untouched. Another layer's
// output ignores them. The specification reserves recon gain for lossy
// codecs; libiamf applies it whatever the codec, which LPCM isolates here.
void recon_gain_smooths_the_demixed_channels() {
    const std::vector<std::array<std::uint8_t, 4>> gains{
        {255, 255, 255, 255}, {128, 200, 64, 255}, {0, 255, 128, 30}, {255, 100, 200, 90}, {60, 60, 60, 60}, {255, 255, 255, 255}};
    const auto s = sc::chain({.recon_gains = gains});
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(s.bytes, {}, elements);
    CHECK(frames.size() == gains.size());
    constexpr unsigned olen = sc::frame / 16;
    auto hanning = [](unsigned n) { return 0.5 - 0.5 * std::cos(2 * 3.141592653589793 * n / (2.0 * olen - 1)); };
    const unsigned demixed[]{sc::Lrs, sc::Rrs, sc::Ltb, sc::Rtb};
    std::array<double, 4> previous{1, 1, 1, 1};
    double largest = 0;
    for (std::size_t k = 0; k < frames.size(); ++k) {
        auto expected = demix(s.units[k], 4, 1, 1);
        for (unsigned j = 0; j < 4; ++j) {
            const double ma = 2.0 / 8 * gains[k][j] / 255.0 + (1 - 2.0 / 8) * previous[j];
            for (unsigned n = 0; n < sc::frame; ++n) {
                const double start = n < olen ? hanning(n) : 1.0, stop = n < olen ? hanning(n + olen) : 0.0;
                expected[demixed[j]][n] *= previous[j] * stop + ma * start;
            }
            previous[j] = ma;
        }
        largest = std::max(largest, largest_difference(frames[k].elements.at(0), expected));
    }
    CHECK(largest < 1e-5);
    // The gains change the output: after a recon gain of 0, the third frame's
    // Lrs ends at MA = 0.25 * 0 + 0.75 * (0.25 * 128 / 255 + 0.75), about 0.66.
    const double ma = 0.75 * (0.25 * 128 / 255 + 0.75);
    CHECK(std::abs(frames[2].elements[0].planes[sc::Lrs].samples[sc::frame - 1] -
                   ma * demix(s.units[2], 4, 1, 1)[sc::Lrs][sc::frame - 1]) < 1e-6);
    const auto lower = decode(s.bytes, {.playback_sound_system = 2}, elements);
    for (std::size_t k = 0; k < lower.size(); ++k)
        CHECK(largest_difference(lower[k].elements.at(0), demix(s.units[k], 3, 1, 1)) < 1e-5);
}

// A mono base layer under a stereo layer that adds L2: mono playback gives
// the mono, a centre bed; stereo and the default give R2 = 2 Mono - L2
// (S1to2), which restores the source's right channel up to the rounding of
// the mono.
void mono_base_layer() {
    const auto s = sc::mono_and_stereo(3);
    for (const std::optional<std::uint32_t> playback : {std::optional<std::uint32_t>{12}, std::optional<std::uint32_t>{0},
                                                        std::optional<std::uint32_t>{}}) {
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(s.bytes, {.playback_sound_system = playback}, elements);
        const bool mono = playback == 12u;
        CHECK(frames.size() == 3 && elements[0].loudspeaker_layout == (mono ? 0u : 1u));
        for (std::size_t k = 0; k < frames.size(); ++k) {
            const auto& e = frames[k].elements.at(0);
            if (mono) {
                CHECK(largest_difference(e, {s.mono[k]}) < 1e-7 && roles(frames[k]) == std::vector{SpeakerRole::centre});
                continue;
            }
            std::vector<double> r2(sc::frame);
            for (unsigned n = 0; n < sc::frame; ++n) r2[n] = 2 * s.mono[k][n] - s.l2[k][n];
            CHECK(largest_difference(e, {s.l2[k], r2}) < 1e-6 && largest_difference(e, {s.l2[k], s.r2[k]}) < 1e-6);
            CHECK(roles(frames[k]) == (std::vector{SpeakerRole::front_left, SpeakerRole::front_right}));
        }
    }
}

} // namespace

int main() {
    try {
        each_layer_for_its_playback_layout();
        recon_gain_smooths_the_demixed_channels();
        mono_base_layer();
    } catch (const std::exception& error) {
        std::cerr << "iamf scalable test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "iamf scalable: layers, output gains, recon gains and a mono base layer match the de-mixer\n";
    return 0;
}
