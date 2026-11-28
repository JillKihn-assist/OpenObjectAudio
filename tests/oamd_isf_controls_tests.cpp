// SPDX-License-Identifier: Apache-2.0
#include "fixtures/oamd_render_stream.hpp"
#include "../src/renderers/oamd_gains.hpp"
#include OOA_TEST_ISF_HEADER

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace ooa::etsi_ts103190;
using Error = OamdRenderError;
using Layout = OamdLayout;
using Role = SpeakerRole;
using ooa::test::Stream;

#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + " " #x); } while (false)

// Authored ISF metadata, custom height = -12 dB in each target configuration.
// M3 inactive; M2 and U1 at -6 dB; U2 exempt from trim when present.
constexpr std::array pcm_packets{
    "0620216000e00f1252929168104c0981302604c0981302604c00",
    "0e22219000e00f12528424a4210170104c0981302604c0981302604c8100",
    "122421a000e00f125284210929084170104c0981302604c0981302604c8040",
    "1a2621d000e00f1252842108424a4210840178104c0981302604c0981302604c801000",
    "1c2821d000e00f125284210929084210842178104c0981302604c0981302604c804000",
};
constexpr auto height_packet = "0620215000e00f10842168104c0981302604c0981302604c00";
constexpr auto default_packet = "0620215000e00f1084210000";
constexpr auto disabled_packet = "0620215000e00f1084210008";
constexpr auto exempt_upper_packet = "0620215000e00f10842168104c0981302604c0981302604c88";

// The same source gains and activity, with M trim exemptions and surround=-6 dB.
constexpr std::array constant_pcm_packets{
    "0620216000e00f1252929104808346068c0d181a30346068c0d181a303467800",
    "0e22219000e00f12528424a4210104808346068c0d181a30346068c0d181a303467e80",
    "122421a000e00f125284210929084104c08346068c0d181a30346068c0d181a303467fa000",
    "1a2621d000e00f1252842108424a4210840104c08346068c0d181a30346068c0d181a303467fe800",
    "1c2821d000e00f125284210929084210842104c08346068c0d181a30346068c0d181a303467fa000",
};
constexpr auto constant_packet = "0620215000e00f10842104808346068c0d181a30346068c0d181a303467800";
constexpr auto equal_packet = "0620215000e00f1084210480834406880d101a2034406880d101a203447800";
constexpr auto pure_equal_packet = "0620215000e00f1084216810480901202404809012024048f0";
constexpr auto equivalent_packet = "0620215000e00f10842104808336066c0cd819b0336066c0cd819b03367800";
constexpr auto varying_packet = "0620215000e00f1084210480836406c80d901b2036406c80d901b203647800";
constexpr auto active_middle_packet = "0620215000e00f10842104408346068c0d181a30346068c0d181a3034600";
constexpr auto absent_height_packet = "0620215000e00f1084216810280500a0140280500a014028f0";
constexpr auto inactive_middle_packet = "0620214000e00fa84104408346068c0d181a30346068c0d181a3034600";
constexpr auto exempt_constant_packet = "0620215000e00f10842104808346068c0d181a30346068c0d181a303467c00";
constexpr auto slow_packet = "0620215000efff10842104808346068c0d181a30346068c0d181a303467800";
constexpr auto centre_constant_packet = "0620215000e00f1084210580838460708c0e1181c23038460708c0e1181c2303846780";
constexpr auto top_constant_packet = "0620215000e00f10842105c087465c7465c7465c7465c7465c7465c7465c7465c7465fc0";
constexpr auto warp_constant_packet = "0620215000e00f10842104848346068c0d181a30346068c0d181a303467800";

OamdFrame decode(std::string_view hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
    auto result = OamdDecoder{}.decode({bytes, 0, bytes.size() * 8});
    CHECK(result.error == OamdError::none && result.frame.issues.empty());
    return std::move(result.frame);
}

std::unique_ptr<OamdRenderer> renderer(SpeakerLayout layout,
                                       std::span<const OamdIsfMatrixView> tables = isf_matrices,
                                       OamdRenderProfile profile = OamdRenderProfile::ooa_room_v1) {
    auto setup = OamdRenderer::create({std::move(layout), 48000, 7, {},
                                       OamdColdStart::silence_until_first_update, tables, profile});
    CHECK(setup.renderer && setup.renderer->render_profile() == profile);
    return std::move(setup.renderer);
}

void controlled_pcm(const std::array<const char*, 5>& packets) {
    // TS 103 190-2 A.25 decoder modes for the six physical target layouts.
    constexpr std::array presets{Layout::stereo, Layout::surround_5_1, Layout::surround_7_1,
                                 Layout::surround_5_1_2_top_side, Layout::surround_5_1_4,
                                 Layout::surround_7_1_2_top_side};
    constexpr std::array modes{0, 1, 2, 4, 5, 6};
    double worst{};
    for (std::size_t fmt = 0; fmt < packets.size(); ++fmt) {
        const auto native = decode(packets[fmt]);
        CHECK(native.program.isf_format == fmt);
        const auto& trim = std::get<OamdTrim>(native.elements.at(1).data);
        for (const auto& cfg : trim.configs) CHECK(cfg.height_db == -12.);
        for (std::size_t p = 0; p < presets.size(); ++p) {
            auto layout = make_oamd_layout(presets[p]);
            std::ranges::reverse(layout);
            auto processor = renderer(layout);
            Stream stream;
            stream.submit(native);
            const auto& table = isf_matrices[10 * fmt + modes[p]];
            // The update at 32 and its 7-sample ramp cross the slice boundary at 35.
            for (unsigned count : {612u, 3u, 921u}) {
                const auto bound = stream.take(count);
                const auto result = processor->process(*bound);
                CHECK(result.audio && std::ranges::equal(result.audio->layout, layout, std::equal_to{},
                                                         &Speaker::role, &Speaker::role));
                const auto& audio = *result.audio;
                for (std::size_t out = 0; out < layout.size(); ++out) {
                    const auto canonical = layout.size() - 1 - out;
                    const auto col = canonical > 3 ? canonical - 1 : canonical;
                    for (unsigned i = 0; i < count; ++i) {
                        double expected{};
                        if (layout[out].role != Role::lfe) {
                            for (std::size_t r = 0; r < table.inputs.size(); ++r) {
                                const auto& slot = table.inputs[r];
                                const bool middle = slot.ring == OamdRing::middle;
                                const bool upper = slot.ring == OamdRing::upper;
                                if (middle && slot.number == 3) continue;
                                const bool attenuated = (middle && slot.number == 2) || (upper && slot.number == 1);
                                const bool trimmed = !middle && !(upper && slot.number == 2);
                                const double db = (attenuated ? -6. : 0.) + (trimmed ? -12. : 0.);
                                const double weight = table.coefficients[r * table.outputs.size() + col];
                                expected += bound->audio.row(r)[i] * weight * std::pow(10., db / 20);
                            }
                        }
                        const auto t = audio.info.start_sample + i;
                        const auto ramp = std::clamp((t - 31) / 8., 0., 1.);
                        const auto error = std::abs(audio.planes[out][i] - ramp * expected);
                        worst = std::max(worst, error);
                        CHECK(error < 2e-6);
                    }
                }
            }
        }
    }
    std::cout << "5 bound formats x 6 permuted targets, max PCM error " << worst << '\n';
}

void matrix_only_30_tracks() {
    auto target = oamd_render::qualify(make_oamd_layout(Layout::surround_5_1_4));
    CHECK(target);
    target->profile = OamdRenderProfile::ooa_room_v1;
    CHECK(oamd_render::prepare_isf(*target, isf_matrices) == Error::none);
    const auto& table = isf_matrices[55]; // SR15.9.5.1, 5.x.4 outputs
    CHECK(table.inputs.size() == 30 && table.inputs.back().ring == OamdRing::zenith);
    for (const auto& [packet, db] : {std::pair{height_packet, -12.}, {constant_packet, -12.}, {equal_packet, -6.}}) {
        const auto config_frame = decode(packet);
        const auto& config = std::get<OamdTrim>(config_frame.elements.at(1).data).configs.at(7);
        for (std::size_t r = 0; r < table.inputs.size(); ++r) {
            const auto slot = table.inputs[r];
            auto selected = config;
            if (slot.ring == OamdRing::middle && config.surround_db) selected.mode = OamdTrimMode::disabled;
            std::vector<double> row;
            CHECK(oamd_render::isf_control_row(*target, slot, selected, false, row) == Error::none);
            CHECK(row.size() == 10 && row[3] == 0);
            for (std::size_t col = 0; col < table.outputs.size(); ++col) {
                const auto factor = slot.ring == OamdRing::middle ? 1. : std::pow(10., db / 20);
                CHECK(row[col < 3 ? col : col + 1] == table.coefficients[r * table.outputs.size() + col] * factor);
            }
        }
    }
}

void cancellation() {
    const auto& stereo = isf_matrices[0];
    const double middle = stereo.coefficients[0], upper = stereo.coefficients[6];
    CHECK(std::abs(middle - .56612289) < 1e-7 && std::abs(upper - .61250198) < 1e-7);
    const double m1 = -.5 * upper / middle;
    const auto stimulus = [m1](Role role, unsigned i) {
        const double amplitude = role == Role::front_left ? m1 : role == Role::surround_left ? .5 : 0.;
        return static_cast<float>(amplitude * std::sin(.053 * i));
    };
    double neutral_peak{}, controlled_peak{};
    for (const auto& [packet, apply_height] : {std::pair{height_packet, true}, {constant_packet, true}, {default_packet, false},
                                               {disabled_packet, false}, {exempt_upper_packet, false},
                                               {exempt_constant_packet, false}}) {
        Stream stream;
        stream.submit(decode(packet), 0, 0, 0, {}, JocSignalStatus::ok, {}, stimulus);
        const auto frame = stream.take(1536);
        for (const auto profile : {OamdRenderer::profile, OamdRenderProfile::ooa_room_v1}) {
            const bool trimmed = profile == OamdRenderProfile::ooa_room_v1 && apply_height;
            auto setup = renderer(make_oamd_layout(Layout::stereo), isf_matrices, profile);
            const auto result = setup->process(*frame);
            CHECK(result.audio);
            for (const auto& plane : result.audio->planes) {
                for (unsigned i = 617; i < plane.size(); ++i) {
                    // QMF synthesis is linear. The two bound tracks share the same reconstructed wave.
                    const auto reference = 2. * frame->audio.row(3)[i];
                    const auto gain = trimmed ? -.22932422 : 0.;
                    CHECK(std::abs(plane[i] - gain * reference) < 2e-6);
                    auto& peak = trimmed ? controlled_peak : neutral_peak;
                    peak = std::max(peak, std::abs(static_cast<double>(plane[i])));
                }
            }
        }
    }
    CHECK(controlled_peak > .01 && neutral_peak < 2e-6);
    std::cout << "stereo cancellation peaks, neutral " << neutral_peak << ", -12 dB " << controlled_peak << '\n';
}

void overlapping_height_controls() {
    for (const auto& [packet, conflict] : {std::pair{height_packet, true}, {exempt_upper_packet, false}}) {
        Stream stream;
        auto processor = renderer(make_oamd_layout(Layout::stereo));
        stream.submit(decode(default_packet), 0, 0, 0, 3072);
        const auto first = stream.take(1536);
        CHECK(processor->process(*first).audio);
        stream.submit(decode(packet), 1536, 1);
        const auto second = stream.take(1536);
        const auto result = processor->process(*second);
        if (conflict) {
            CHECK(result.error == Error::ambiguous_frame_controls && result.diagnostic);
            CHECK(result.diagnostic->source == first->audio_owner && result.diagnostic->slot_index == 3);
        } else {
            CHECK(result.error == Error::none && result.audio);
        }
    }
}

void constant_boundaries() {
    const auto render = [](const char* packet, Layout layout, Error error, unsigned slot = 0) {
        Stream stream;
        stream.submit(decode(packet));
        const auto frame = stream.take(1536);
        auto result = renderer(make_oamd_layout(layout))->process(*frame);
        CHECK(result.error == error);
        if (error == Error::none) {
            CHECK(result.audio);
            return result.audio->planes;
        }
        CHECK(!result.audio && result.diagnostic);
        CHECK(result.diagnostic->source == frame->audio_owner && result.diagnostic->slot_index == slot);
        return std::vector<std::vector<float>>{};
    };
    for (const auto layout : {Layout::stereo, Layout::surround_5_1_4}) {
        const auto pure = render(height_packet, layout, Error::none);
        CHECK(render(constant_packet, layout, Error::none) == pure);
        CHECK(render(equivalent_packet, layout, Error::none) == pure);
        CHECK(render(equal_packet, layout, Error::none) == render(pure_equal_packet, layout, Error::none));
        CHECK(render(centre_constant_packet, layout, Error::none) == pure);
        render(active_middle_packet, layout, Error::unsupported_isf_trim);
        render(varying_packet, layout, Error::unsupported_isf_trim, 3);
        render(absent_height_packet, layout, Error::unsupported_isf_trim, 3);
        render(top_constant_packet, layout, Error::unsupported_balance, 3);
        const auto upper = render(inactive_middle_packet, layout, Error::none);
        Stream reference;
        auto inactive = decode(height_packet);
        auto& objects = std::get<OamdObjects>(inactive.elements[0].data).updates[0].objects;
        for (unsigned i = 0; i < 3; ++i) objects[i].active = false;
        reference.submit(inactive);
        const auto baseline = renderer(make_oamd_layout(layout))->process(*reference.take(1536));
        CHECK(baseline.audio && upper == baseline.audio->planes);
    }
    render(warp_constant_packet, Layout::surround_5_1_4, Error::unsupported_warp);
    CHECK(render(warp_constant_packet, Layout::surround_7_1_2_top_side, Error::none) ==
          render(constant_packet, Layout::surround_7_1_2_top_side, Error::none));
}

void overlapping_constant_controls() {
    for (const auto* packet : {constant_packet, equivalent_packet, height_packet, equal_packet}) {
        Stream stream;
        auto processor = renderer(make_oamd_layout(Layout::stereo));
        stream.submit(decode(constant_packet), 0, 0, 0, 3072);
        const auto first = stream.take(1536);
        CHECK(processor->process(*first).audio);
        stream.submit(decode(packet), 1536, 1);
        const auto second = stream.take(1536);
        const auto result = processor->process(*second);
        if (packet == equal_packet) {
            CHECK(result.error == Error::ambiguous_frame_controls && result.diagnostic);
            CHECK(result.diagnostic->source == first->audio_owner && result.diagnostic->slot_index == 3);
        } else {
            CHECK(result.audio && result.error == Error::none);
            const auto& table = isf_matrices[0];
            for (unsigned out = 0; out < 2; ++out) {
                for (unsigned n = 0; n < 1536; ++n) {
                    double expected{};
                    for (unsigned i = 0; i < 4; ++i)
                        expected += second->audio.row(i)[n] * table.coefficients[2 * i + out] *
                                    (i == 3 ? std::pow(10., -.6) : 1.);
                    CHECK(std::abs(result.audio->planes[out][n] - expected) < 2e-6);
                }
            }
        }
    }
}

void interrupted_constant_ramp() {
    const auto layout = make_oamd_layout(Layout::surround_5_1_4);
    auto processor = renderer(layout);
    const auto& table = isf_matrices[5];
    double worst{};
    const auto run = [&](unsigned chunk) {
        Stream stream;
        std::vector<std::vector<float>> pcm(layout.size());
        for (unsigned owner = 0; owner < 2; ++owner) {
            const auto native = decode(owner == 0 ? slow_packet : equal_packet);
            const auto& update = std::get<OamdObjects>(native.elements[0].data).updates[0];
            CHECK(update.start_sample == 32 && update.ramp_samples == (owner == 0 ? 2047 : 7));
            stream.submit(native, owner * 1536, owner);
            for (unsigned remaining = 1536; remaining;) {
                const auto count = std::min(chunk, remaining);
                remaining -= count;
                const auto frame = stream.take(count);
                const auto result = processor->process(*frame);
                CHECK(result.audio);
                for (unsigned out = 0; out < layout.size(); ++out) {
                    const unsigned column = out > 3 ? out - 1 : out;
                    for (unsigned n = 0; n < count; ++n) {
                        const auto t = result.audio->info.start_sample + n;
                        double expected{};
                        if (layout[out].role != Role::lfe) {
                            for (unsigned row = 0; row < 4; ++row) {
                                const double first = row == 3 ? std::pow(10., -.6) : 1.;
                                const double last = row == 3 ? std::pow(10., -.3) : 1.;
                                // At 1567 the first ramp has advanced 1536/2048 = 3/4.
                                const double gain = t < 1568 ? first * std::clamp((t - 31) / 2048., 0., 1.) :
                                    std::lerp(.75 * first, last, std::clamp((t - 1567) / 8., 0., 1.));
                                expected += frame->audio.row(row)[n] * table.coefficients[9 * row + column] * gain;
                            }
                        }
                        worst = std::max(worst, std::abs(result.audio->planes[out][n] - expected));
                        CHECK(std::abs(result.audio->planes[out][n] - expected) < 2e-6);
                    }
                    const auto& samples = result.audio->planes[out];
                    pcm[out].insert(pcm[out].end(), samples.begin(), samples.end());
                }
            }
        }
        return pcm;
    };
    const auto entire = run(1536);
    processor->reset(7);
    CHECK(run(257) == entire);
    processor->reset(7);
    CHECK(run(1536) == entire);
    std::cout << "constant trim interrupted ramp, reset and 257/1536 slices, max PCM error " << worst << '\n';
}

void controls_and_provenance() {
    constexpr auto centre = "0620215000e00f108421681010020040080100200400801000";
    constexpr auto upper_centre = "0620214000e00fa841681010020040080100200400801000";
    constexpr auto surround = "0620215000e00f1084216810280500a0140280500a01402800";
    constexpr auto exempt_surround = "0620215000e00f1084216810280500a0140280500a014028f8";
    constexpr auto listener = "0620215000e00f10842170110b90b90b90b90b90b90b90b90b80";
    constexpr auto upper_listener = "0620214000e00fa84170110b90b90b90b90b90b90b90b90b80";
    constexpr auto top = "0620215000e00f10842170108388388388388388388388388380";
    constexpr auto warp = "0620215000e00f1084210088"; // Global warp, trim disabled.
    const auto check = [](const char* packet, Layout layout, Error expected, unsigned slot = 0,
                          std::span<const OamdIsfMatrixView> tables = isf_matrices) {
        Stream stream;
        auto native = decode(packet);
        stream.submit(native);
        auto frame = stream.take(1536);
        auto actual = renderer(make_oamd_layout(layout), tables)->process(*frame);
        CHECK(actual.error == expected);
        if (expected == Error::none) {
            // Mutually exclusive ring/target tools and slot overrides select the standard row.
            std::erase_if(native.elements, [](const auto& el) { return std::holds_alternative<OamdTrim>(el.data); });
            Stream reference;
            reference.submit(native);
            auto neutral = renderer(make_oamd_layout(layout), tables)->process(*reference.take(1536));
            CHECK(actual.audio && neutral.audio && neutral.audio->planes == actual.audio->planes);
            CHECK(std::ranges::any_of(actual.audio->planes, [](const auto& plane) {
                return std::ranges::any_of(plane, [](float s) { return std::abs(s) > .01f; });
            }));
        } else {
            CHECK(!actual.audio && actual.diagnostic);
            CHECK(actual.diagnostic->source == frame->updates.at(0).source);
            CHECK(actual.diagnostic->element_index == frame->updates.at(0).element_index);
            CHECK(actual.diagnostic->slot_index == slot);
        }
    };
    check(centre, Layout::stereo, Error::unsupported_isf_trim);
    check(centre, Layout::surround_5_1, Error::none);
    check(upper_centre, Layout::stereo, Error::none);
    check(surround, Layout::surround_7_1, Error::unsupported_isf_trim);
    check(exempt_surround, Layout::stereo, Error::none);
    check(listener, Layout::surround_5_1, Error::unsupported_balance);
    check(upper_listener, Layout::surround_5_1, Error::none);
    check(top, Layout::surround_5_1, Error::unsupported_balance, 3);
    check(warp, Layout::surround_5_1_2_top_side, Error::unsupported_warp);
    check(warp, Layout::surround_7_1_2_top_side, Error::none);
    check(height_packet, Layout::stereo, Error::missing_isf_matrix, 0, {});
}
} // namespace

int main() {
    try {
        controlled_pcm(pcm_packets);
        controlled_pcm(constant_pcm_packets);
        matrix_only_30_tracks();
        cancellation();
        overlapping_height_controls();
        constant_boundaries();
        overlapping_constant_controls();
        interrupted_constant_ramp();
        controls_and_provenance();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
