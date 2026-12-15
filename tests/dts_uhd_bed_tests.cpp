// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_bed.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace dts_uhd_fixture;
using group_data::header;
using uhd_fixture::variable;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

DtsUhdSceneDecoder decoder() {
    return DtsUhdSceneDecoder({}, DtsUhdIndexWidth::automatic, DtsUhdScale::strict,
                              std::nullopt, DtsUhdNewPoints::strict, DtsUhdBedOrder::mask);
}

void define(Bits& md, unsigned layout, unsigned first = 0) {
    md.put(3, 0b101); // Dynamic, active
    md.put(3, 0); md.put(3, 7); md.put(1, 0);
    variable(md, 3, {1, 4, 4, 8});
    variable(md, first, {3, 3, 4, 8});
    md.put(2, 0); md.put(4, layout);
}

// The stereo case is implicit. Three or more channels can signal
// exceptions. Bits 0x08 and 0x1000 in an explicit mask name LFE1 and LFE2.
void masks() {
    for (auto [index, mask] : {std::pair{14u, 0x100fu}, {15u, 0xc0007u}}) {
        auto md = header(true, {7});
        define(md, index);
        md.put(index == 14 ? 16 : 32, mask);
        md.put(3, 0);
        auto parsed = DtsUhdObjects{}.parse(md.data, true, 512);
        CHECK(parsed && parsed.beds.size() == 1);
        const auto& bed = parsed.beds[0];
        CHECK(bed.channel_mask == mask && bed.gains == std::vector<double>{1});
        if (index == 14) {
            CHECK(bed.layout.size() == 7 && bed.layout[5].role == SpeakerRole::lfe);
            CHECK(bed.layout.back().role == SpeakerRole::lfe2);
        } else {
            CHECK(bed.layout.size() == 9 && bed.layout[5].role == SpeakerRole::top_front_left);
            CHECK(bed.layout.back().position->elevation == 60);
        }
    }
    auto md = header(true, {7});
    define(md, 15);
    md.put(32, 1u << 31);
    CHECK(DtsUhdObjects{}.parse(md.data, true, 512).error == "invalid_dts_uhd_channel_mask");
    auto nav = header(true, {7});
    define(nav, 1, 31);
    CHECK(DtsUhdObjects{}.parse(nav.data, true, 512).error == "invalid_dts_uhd_object_navigation");
}

// One raw C waveform is mixed to FL (or FR). Other columns have
// no contribution. The 5.1 input has only five full-band columns.
void matrix(Bits& md, bool share, bool swap, bool negative) {
    md.put(1, share); md.put(2, 0); md.put(1, negative);
    md.put(1, 0); md.put(12, 7); md.put(1, 0);
    md.put(5, swap ? 4 : 2);
    if (negative) md.put(1, 1);
    md.put(6, 60);
    md.put(20, 0);
}

enum class Receiver { shared, local, conflict };

// AP 0 has two chunks in alternating wire order. The first bed is 5.1,
// the second 5.0 starting at waveform 1. Changing the matrix must not
// change the recipient's waveform offset, object gain or LFE routing.
void sharing(Receiver mode) {
    DtsUhdDirectoryProbe probe;
    auto stream = decoder();
#ifdef OOA_TEST_EAR_RENDERER
    auto output = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, 1).renderer;
    CHECK(output);
#endif
    for (unsigned au = 0; au < 3; ++au) {
        const bool sync = !au;
        std::vector<Bytes> metadata;
        for (bool second : {false, true}) {
            const bool rem = !second || mode != Receiver::shared;
            auto md = header(sync, {second ? 9u : 7u});
            if (sync) {
                define(md, second ? 12 : 3, second);
                md.put(1, rem);
                md.put(2, 3); md.put(6, second ? 54 : 60);
            } else {
                md.put(2, 3);
                md.put(1, au == 2);
                if (au == 2) {
                    md.put(1, 0); // Hold gain.
                    if (rem) md.put(1, 1);
                }
            }
            if (au != 1 && rem) matrix(md, !second || mode == Receiver::conflict, au == 2, second);
            md.put(1, 0); // Hold for the second tick.
            if (rem) {
                if (sync) { md.put(2, 3); md.put(5, 0); }
                else md.put(1, 0);
            }
            md.put(1, 0);
            metadata.push_back(std::move(md.data));
        }
        if (au == 1) std::swap(metadata[0], metadata[1]);
        auto [common, set] = hoa_xll(6, 1024 * au);
        const auto packet = uhd_fixture::frame(sync, metadata, {{2, 0x40, common, sync}, {3, 0x41, set, sync}},
                                                true, 1024, 2, 0, {uhd_fixture::Presentation{}}, true);
        auto parsed = probe.probe_frame(packet, true);
        CHECK(parsed.status == DtsProbeStatus::frame_ready);
        auto scene = stream.decode(parsed.frame, 1, au * 1024);
        CHECK(scene && scene.frame->data().elements.size() == 2 && scene.waveform_count == 6);
        const auto& receiver = scene.frame->data().elements[au == 1 ? 0 : 1];
        CHECK(receiver.id == ElementId{2305});
        const auto& mixes = receiver.layout_mixes;
        if (mode == Receiver::conflict) {
            CHECK(mixes.empty() && scene.frame->data().elements[au == 1 ? 1 : 0].layout_mixes.empty());
        } else {
            CHECK(mixes.size() == (mode == Receiver::shared ? 2 : 4));
            CHECK(mixes.front().fallback == (mode == Receiver::shared));
            CHECK(mixes.front().terms.front().signal == SignalId{770});
            CHECK(mixes.front().terms.front().output == (au == 2 ? 2u : 1u));
        }
#ifdef OOA_TEST_EAR_RENDERER
        const auto result = output->process(*scene.frame);
        CHECK(result.audio);
        const auto& pcm = result.audio->planes;
        for (unsigned t = 0; t < 1024; ++t) {
            const auto input = [&](unsigned ch) {
                const auto n = 1024 * au + t;
                return (n >> ch & 1 ? -1.0 : 1.0) * (1000 * (ch + 1) + n) / 32768;
            };
            constexpr double gain = 23170.0 / 32768;
            const double mixed = input(0) + (mode == Receiver::local ? -gain : gain) * input(1);
            CHECK(pcm[3][t] == input(5));
            if (mode == Receiver::conflict) {
                CHECK(std::abs(pcm[2][t] - mixed) < 1e-7);
                CHECK(std::abs(pcm[0][t] - (input(1) + gain * input(2))) < 1e-7);
            } else {
                CHECK(std::abs(pcm[au == 2 ? 1 : 0][t] - mixed) < 1e-7);
                CHECK(pcm[2][t] == 0 && pcm[4][t] == 0 && pcm[5][t] == 0);
            }
        }
#endif
        stream = stream.clone(1);
    }
}

// Two presentations in one stream use the same L/R waveforms. The
// dependent AP offers a shared matrix; it must not leak into the other AP.
// At 96 kHz a 512-tick period covers 1024 samples.
void dependency(std::optional<unsigned> smoothing) {
    auto donor = header(false, {7});
    donor.put(1, 0); // Studio absent, dependent AP has no scale header.
    define(donor, 14);
    donor.put(16, 2); donor.put(1, 1); // Explicit LR with matrix.
    donor.put(1, 0); // Unity.
    donor.put(1, 1); donor.put(2, 0); donor.put(1, 0); // Shared, unsigned.
    donor.put(1, 0); donor.put(12, 1); donor.put(1, 1); // Any layout with centre.
    donor.put(1, 1); donor.put(6, 48); donor.put(1, 0);
    donor.put(1, 0); // Hold.
    donor.put(1, smoothing.has_value());
    if (smoothing) { donor.put(1, 1); donor.put(5, *smoothing); }
    donor.put(1, 0);
    Bits primary;
    primary.put(8, 1);
    variable(primary, 1, {0, 2, 4, 4});
    primary.put(4, 0); group_data::id(primary, 11); primary.put(6, 0);
    define(primary, 1); primary.put(3, 0);
    std::vector<uhd_fixture::Presentation> aps(2);
    aps[0].selectable = false;
    aps[1].dependencies = 1;
    auto [common, set] = xll(2048, 0, 13);
    const auto bytes = uhd_fixture::frame(true, {primary.data, donor.data}, {{2, 0x40, common}, {3, 0x41, set}},
                                          true, 1024, 2, 1, aps, true);
    const auto parsed = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
    CHECK(parsed.status == DtsProbeStatus::frame_ready);
    const auto scene = decoder().decode(parsed.frame, 1, 0);
    if (smoothing != 0u) {
        CHECK(scene.error == "unsupported_dts_uhd_rem_smoothing");
        return;
    }
    CHECK(scene && scene.frame->data().elements.size() == 2);
    CHECK(scene.frame->data().elements[1].layout_mixes.empty());
    const auto& edits = scene.frame->data().elements[0].layout_mixes;
    CHECK(edits.size() == 2 && edits[0].begin == 0 && edits[0].end == 1024);
    CHECK(edits[1].begin == 1024 && edits[1].end == 2048 && edits[1].extend);
    CHECK(edits[1].terms.size() == 1 && edits[1].terms[0].gain == 16423.0 / 32768);
}

void bad_matrix() {
    auto prefix = header(true, {7});
    define(prefix, 3);
    prefix.put(1, 1); prefix.put(1, 0); // REM, default gain.
    prefix.put(4, 0); // Private, one unsigned matrix.
    auto lfe = prefix;
    lfe.put(1, 0); lfe.put(12, 8);
    CHECK(DtsUhdObjects{}.parse(lfe.data, true, 512).error == "invalid_dts_uhd_rem_channel_mask");
    auto coeff = prefix;
    coeff.put(1, 0); coeff.put(12, 2); coeff.put(1, 0); coeff.put(2, 1); coeff.put(6, 61);
    CHECK(DtsUhdObjects{}.parse(coeff.data, true, 512).error == "invalid_dts_uhd_rem_coefficient");
    auto cut = prefix;
    cut.put(3, 7); cut.put(18, 3);
    CHECK(DtsUhdObjects{}.parse(cut.data, true, 512).error == "short_dts_uhd_object_metadata");
}
} // namespace

int main() try {
    masks();
    bad_matrix();
    dependency(0);
    dependency(17);
    dependency(std::nullopt);
    for (auto mode : {Receiver::shared, Receiver::local, Receiver::conflict}) sharing(mode);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
