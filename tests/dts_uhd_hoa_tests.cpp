// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>

#include "fixtures/dts_uhd_hoa.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace dts_uhd_fixture;
using namespace group_data;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

void field(Bits& md, unsigned adapter, unsigned count, unsigned first = 0, bool fixed = false) {
    md.put(1, 1); md.put(1, fixed); md.put(1, 1);
    md.put(3, 4); md.put(3, 7); md.put(1, 0);
    uhd_fixture::variable(md, 3, {1, 4, 4, 8});
    uhd_fixture::variable(md, first, {3, 3, 4, 8});
    md.put(2, 0);
    uhd_fixture::variable(md, count - 1, {1, 3, 3, 4});
    md.put(3, adapter);
}

void masks() {
    const auto parse = [](unsigned adapter, unsigned count) {
        auto md = header(true, {7});
        field(md, adapter, count);
        md.put(3, 0); // No rendering exceptions, unity gain, no extension.
        return DtsUhdObjects{}.parse(md.data, true, 512);
    };
    for (unsigned n = 1; n <= 5; ++n) {
        const auto result = parse(0, n * n);
        CHECK(result && result.hoa.size() == 1);
        const auto& ambix = result.hoa[0];
        CHECK(ambix.order == n - 1 && ambix.terms.size() == n * n);
        for (unsigned i = 0; i < n * n; ++i)
            CHECK(ambix.terms[i].input == i && ambix.terms[i].acn == i && ambix.terms[i].coefficient == 1);
    }

    const auto mono = parse(4, 1);
    CHECK(mono && mono.hoa.front().order == 0 && mono.hoa.front().terms.size() == 1);
    CHECK(mono.hoa.front().terms[0].acn == 0 && mono.hoa.front().terms[0].coefficient == 1);
    CHECK(parse(5, 2).error == "invalid_dts_uhd_hoa_waveforms");

    // Table 7-31 lists the nine mHnV counts. Each ring drops the
    // central harmonics above the specified vertical order.
    struct Shape { unsigned count, order, vertical; };
    constexpr Shape shapes[] = {{8, 2, 1}, {12, 3, 1}, {15, 3, 2}, {16, 4, 1}, {20, 5, 1},
                                {21, 4, 2}, {24, 4, 3}, {27, 5, 2}, {32, 5, 3}};
    for (const auto& shape : shapes) {
        const auto result = parse(6, shape.count);
        CHECK(result && result.hoa.size() == 1);
        const auto& field = result.hoa.front();
        CHECK(field.terms.size() == shape.count && field.order == shape.order);
        unsigned previous{};
        for (unsigned i = 0; i < shape.count; ++i) {
            const auto& term = field.terms[i];
            CHECK(term.input == i && term.coefficient == 1);
            CHECK(i == 0 ? term.acn == 0 : term.acn > previous);
            const auto c = hoa_acn_component(SignalId{1}, term.acn);
            CHECK(c.order <= shape.order && c.order <= shape.vertical + unsigned(std::abs(c.degree)));
            previous = term.acn;
        }
    }
    for (auto [adapter, count] : {std::pair{0u, 3u}, {1u, 4u}, {2u, 3u}, {4u, 4u}, {5u, 5u}, {6u, 9u}})
        CHECK(parse(adapter, count).error == "invalid_dts_uhd_hoa_waveforms");
    CHECK(parse(7, 2).error == "unsupported_dts_uhd_hoa_adapter");
    CHECK(parse(4, 11).error == "unsupported_dts_uhd_hoa_order");
}

void matrix() {
    auto md = header(true, {223});
    field(md, 3, 32);
    md.put(2, 3); // Fourth order, 25 rows.
    for (unsigned col = 0; col < 32; ++col) {
        md.put(25, 0x1ffffff);
        for (unsigned row = 0; row < 25; ++row) {
            md.put(1, (row + col) % 2);
            md.put(6, 60);
        }
    }
    md.put(3, 0);
    const auto result = DtsUhdObjects{}.parse(md.data, true, 512);
    CHECK(result && result.hoa.size() == 1);
    const auto& terms = result.hoa[0].terms;
    CHECK(terms.size() == 800);
    for (unsigned i = 0; i < 800; ++i) {
        CHECK(terms[i].input == i / 25 && terms[i].acn == i % 25);
        CHECK(terms[i].coefficient == (i % 2 ? -2.0 : 2.0));
    }
    md.data.pop_back();
    CHECK(DtsUhdObjects{}.parse(md.data, true, 512).error == "short_dts_uhd_object_metadata");
    for (unsigned code = 61; code < 64; ++code) {
        auto bad = header(true, {7});
        field(bad, 3, 1);
        bad.put(2, 0); bad.put(4, 1); bad.put(7, code); bad.put(3, 0);
        CHECK(DtsUhdObjects{}.parse(bad.data, true, 512).error == "invalid_dts_uhd_hoa_coefficient");
    }
    auto rem = header(true, {7});
    field(rem, 0, 4);
    rem.put(1, 1);
    CHECK(DtsUhdObjects{}.parse(rem.data, true, 512).error == "unsupported_dts_uhd_hoa_rendering_exception");
}

void group_selection() {
    auto md = header(true, {7, 11, 224});
    field(md, 3, 2, 0, true);
    hoa_matrix(md);
    md.put(3, 0);
    source(md, 0, {120});
    md.put(2, 1); // Dynamic group selects the static field.
    members(md, {7, 11}, 1);
    md.put(1, 0);
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    for (unsigned au = 0; au < 3; ++au) {
        if (au) {
            md = header(false, {224});
            md.put(3, 0b101); md.put(2, au == 1 ? 2 : 1); md.put(1, 0);
        }
        const auto bytes = access_unit(md.data, au);
        const auto parsed = probe.probe_frame(bytes, true);
        CHECK(parsed.status == DtsProbeStatus::frame_ready);
        const auto scene = decoder.decode(parsed.frame, 1, 512 * au);
        CHECK(scene && scene.frame->data().elements.size() == 1);
        CHECK(scene.metadata.hoa[0].active == (au != 1));
        CHECK(scene.frame->data().planes.size() == (au == 1 ? 2 : 6));
        const auto& element = scene.frame->data().elements[0];
        if (au == 1) CHECK(std::get<MonoObject>(element.content).signal == SignalId{769});
        else CHECK(std::get<HoaScene>(element.content).components.size() == 4);
    }
}

// A seek checkpoint owns the predictor and group activity even when
// another reader retires and reuses the same IDs with a different basis.
void forked_history() {
    auto first = header(true, {223, 255});
    field(first, 3, 2);
    hoa_matrix(first);
    first.put(1, 0); first.put(2, 3); first.put(6, 60); first.put(1, 0);
    first.put(2, 1); members(first, {223}, 1); first.put(1, 0);
    DtsUhdObjects live;
    CHECK(live.parse(first.data, true, 512));
    auto checkpoint = live;
    auto other = header(false, {1});
    source(other, 0, {120}, 60, false);
    const auto retired = live.parse(other.data, false, 512);
    CHECK(retired && retired.hoa.empty() && retired.groups.empty());

    auto back = header(false, {223, 255});
    field(back, 0, 9);
    back.put(3, 0);
    back.put(2, 1); members(back, {223}, 0); back.put(1, 0);
    const auto replaced = live.parse(back.data, false, 512);
    CHECK(replaced && replaced.hoa.size() == 1 && replaced.hoa[0].order == 2 && !replaced.hoa[0].active);
    live.reset();

    auto update = header(false, {223, 255});
    update.put(4, 0b1111); update.put(6, 54); update.put(1, 0);
    update.put(4, 0b1000); // Keep the original group mask.
    const auto restored = checkpoint.parse(update.data, false, 512);
    CHECK(restored && restored.hoa.size() == 1 && restored.hoa[0].active);
    CHECK(restored.hoa[0].order == 1 && restored.hoa[0].terms.size() == 5);
    CHECK(restored.hoa[0].gains.front() == 23170.0 / 32768);
}

// At double clock the second gain takes effect at PCM sample 1024.
// The two fields point at different positions within the same chunk.
void double_clock() {
    auto md = header(true, {0, 223});
    for (unsigned first : {1u, 0u}) {
        field(md, 3, 1, first);
        md.put(2, 3); md.put(25, 1u << 24); md.put(7, 64 + 60);
        md.put(1, 0); md.put(2, 3); md.put(6, 60);
        md.put(2, 3); md.put(6, 0); md.put(1, 0);
    }
    auto [common, set] = xll(2048, 0, 13);
    const auto bytes = uhd_fixture::frame(true, {md.data}, {{2, 0x40, common}, {3, 0x41, set}},
                                          true, 1024, 2, 1, {uhd_fixture::Presentation{}}, true);
    auto parsed = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
    CHECK(parsed.status == DtsProbeStatus::frame_ready);
    const auto scene = DtsUhdSceneDecoder{}.decode(parsed.frame, 1, 50);
    CHECK(scene && scene.waveform_count == 2 && scene.frame->data().planes.size() == 52);
    for (unsigned id : {0u, 223u}) {
        const auto* plane = scene.frame->plane(SignalId{65537 + 256 * id + 24});
        CHECK(plane && plane->samples.size() == 2048);
        for (unsigned i = 0; i < 2048; ++i)
            CHECK(plane->samples[i] == (i < 1024 ? -sample(id == 0, i) / 16384.0f : 0.0f));
    }
    parsed.frame.frame_duration = 2048;
    CHECK(DtsUhdSceneDecoder{}.decode(parsed.frame, 1, 0).error == "invalid_dts_uhd_scene_interval");
}
} // namespace

int main() try {
    masks();
    matrix();
    group_selection();
    forked_history();
    double_clock();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
