// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_multipoint.hpp"
#include "fixtures/dts_uhd_groups.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using uhd_fixture::Bits;
using uhd_fixture::Bytes;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

constexpr std::uint64_t epoch = 0x100000007;

// TS 103 491 Tables 7-22, 7-32 and 7-34. Object 9 covers channels 0 and 1
// of chunk 3. Source 0 moves from left to right at +30 degrees elevation.
// Source 1 stays in front. A gain change applies to both waveforms.
Bytes pair_metadata(unsigned radius = 32, std::optional<unsigned> lambda = 0, bool fixed = false) {
    Bits md;
    md.put(8, 1); md.put(1, 0); md.put(4, 0); md.put(5, 9); md.put(6, 0);
    md.put(1, 1); md.put(1, fixed); md.put(1, 1); // All renderers, active.
    md.put(3, 6); md.put(3, 7); md.put(1, 0);
    uhd_fixture::variable(md, 3, {1, 4, 4, 8});
    md.put(4, 0); md.put(2, 0); md.put(2, 1); md.put(2, 0);
    md.put(2, 3); md.put(6, 60); // Gain = 1.
    md.put(2, 3); md.put(6, radius);
    md.put(1, 1); md.put(8, 100);
    md.put(2, 3); md.put(7, 80);
    md.put(3, 0); // Source 1 uses all defaults.
    md.put(1, !fixed);
    if (!fixed) {
        md.put(1, 1); md.put(6, 48); // Gain = 16423 / 32768.
        md.put(2, 1); md.put(8, 140); md.put(1, 0); // Only azimuth changes.
    }
    md.put(1, lambda.has_value());
    if (lambda) { md.put(1, 1); md.put(5, *lambda); }
    md.put(1, 0);
    return md.data;
}

struct Stream {
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;

    DtsUhdSceneResult decode(const Bytes& bytes, std::int64_t start, std::uint64_t id = epoch) {
        const auto result = probe.probe_frame(bytes, true);
        CHECK(result.status == DtsProbeStatus::frame_ready);
        return decoder.decode(result.frame, id, start);
    }

    DtsUhdSceneResult feed(bool sync, std::vector<Bytes> metadata, std::int64_t start = 0,
                           std::uint64_t id = epoch, unsigned chunk = 3) {
        auto [common, set] = dts_uhd_fixture::xll(1024);
        const auto bytes = uhd_fixture::frame(sync, std::move(metadata),
            {{2, 0x40, std::move(common), sync}, {chunk, 0x41, std::move(set), sync}}, true, 1024);
        return decode(bytes, start, id);
    }
};

ObjectState at(const SceneElement& element, std::int64_t sample) {
    const auto& object = std::get<MonoObject>(element.content);
    return sample_physical(std::get<PhysicalRamp>(motion_at(object, sample)), sample);
}

#ifdef OOA_TEST_EAR_RENDERER
void check_pcm(const RenderedAudio& audio, std::size_t c, unsigned t, double expected) {
    const auto actual = audio.planes[c][t];
    if (std::abs(actual - expected) < 1e-6) return;
    throw std::runtime_error(std::to_string(audio.info.sample_rate) + " Hz, channel " + std::to_string(c) +
        ", sample " + std::to_string(audio.info.start_sample + t) + ", expected " +
        std::to_string(expected) + ", got " + std::to_string(actual));
}

void height_and_gain(const SceneFrame& scene, double lambda) {
    auto setup = EarRenderer::create(make_layout(LayoutPreset::itu_2_5_0), 48000, epoch);
    CHECK(setup.renderer);
    const auto result = setup.renderer->process(scene);
    CHECK(result.audio && result.audio->planes.size() == 8);
    for (unsigned c = 0; c < 8; ++c) {
        const auto role = result.audio->layout[c].role;
        CHECK(result.audio->planes[c].size() == 1024);
        for (unsigned t = 0; t < 1024; ++t) {
            // TS 103 584 §5.2.4. Closed-form step response. After the
            // switch the previous left gain decays while the right rises.
            const auto decay = std::pow(lambda, t % 512 + 1);
            const auto rise = (t < 512 ? 1.0 : 16423.0 / 32768) * (1 - decay);
            const auto held = t < 512 ? 0.0 : (1 - std::pow(lambda, 512)) * decay;
            const auto top = t < 512 ? SpeakerRole::top_front_left : SpeakerRole::top_front_right;
            double expected = 0;
            if (role == top) expected += rise * dts_uhd_fixture::sample(0, t);
            if (role == SpeakerRole::top_front_left) expected += held * dts_uhd_fixture::sample(0, t);
            if (role == SpeakerRole::centre) expected = (rise + held) * dts_uhd_fixture::sample(1, t);
            check_pcm(*result.audio, c, t, expected / 32768);
        }
    }
}
#endif

void timed_sources(unsigned code, double lambda) {
    Stream stream;
    auto first = stream.feed(true, {pair_metadata(32, code)}, -512);
    CHECK(first);
    const auto& data = first.frame->data();
    CHECK(data.info.epoch == epoch && data.info.sample_rate == 48000);
    CHECK(data.info.start_sample == -512 && data.info.sample_count == 1024);
    CHECK(data.elements.size() == 2 && data.planes.size() == 2);
    for (unsigned i = 0; i < 2; ++i) {
        const auto& element = data.elements[i];
        CHECK(element.id == ElementId{2305 + i}); // Object 9, source i.
        CHECK(std::abs(first.frame->gain_smoothing(element.id) - lambda) < 1e-12);
        const auto& object = std::get<MonoObject>(element.content);
        CHECK(object.signal == SignalId{769 + i}); // Chunk 3, channel i.
        const auto* plane = first.frame->plane(object.signal);
        CHECK(plane && plane->samples.size() == 1024);
        for (unsigned t = 0; t < 1024; ++t)
            CHECK(plane->samples[t] == dts_uhd_fixture::sample(i, t) / 32768.0f);
        CHECK(at(element, -1).gain == 1.0 && at(element, 0).gain == 16423.0 / 32768);
    }
    const auto before = at(data.elements[0], -1).position;
    const auto after = at(data.elements[0], 0).position;
    CHECK(std::abs(before.x + std::sqrt(3.0) / 4) < 1e-12);
    CHECK(std::abs(before.y - 0.75) < 1e-12 && std::abs(before.z - 0.5) < 1e-12);
    CHECK(std::abs(after.x + before.x) < 1e-12);
    CHECK(std::abs(after.y - before.y) < 1e-12 && after.z == before.z);
    CHECK(at(data.elements[1], 0).position.y == 1.0);
#ifdef OOA_TEST_EAR_RENDERER
    height_and_gain(*first.frame, lambda);
#endif

    // Object 9, no changes to the sampled points. Activity gates playback.
    const auto off = stream.feed(false, {{0x01, 0x02, 0x60}}, 512);
    CHECK(off && off.frame->data().elements.empty() && off.frame->data().planes.size() == 2);
    const auto on = stream.feed(false, {{0x01, 0x02, 0x70}}, 1536);
    CHECK(on && on.frame->data().elements.size() == 2);
    const auto& resumed = on.frame->data().elements.front();
    CHECK(resumed.id == data.elements.front().id && at(resumed, 1536).position.x == after.x);
    CHECK(at(resumed, 1536).gain == 16423.0 / 32768);
    CHECK(std::abs(on.frame->gain_smoothing(resumed.id) - lambda) < 1e-12);
}

void smoothing_transition(dts_uhd_fixture::Rate rate, bool smooth_right = true) {
    namespace fixture = dts_uhd_fixture;
    Stream stream;
    const unsigned length = 512u << rate.shift;
    const auto first = stream.decode(fixture::frame(512, false, rate, {smooth_right ? 22u : 0u, 0}), 0);
    const auto next = stream.decode(fixture::surround_update(rate, fixture::Smoothing{0, 31}), length);
    CHECK(first && next);

    // The second AU lists IDs 11, 7 instead of 7, 11. The right source
    // switches to an immediate step. The left starts smoothing from unity.
    const ElementId left{1 + 256 * 7}, right{1 + 256 * 11};
    for (const auto* scene : {first.frame.get(), next.frame.get()}) {
        const auto& elements = scene->data().elements;
        CHECK(elements.size() == 2 && scene->data().info.sample_count == length);
        for (const auto id : {left, right}) {
            const auto element = std::ranges::find(elements, id, &SceneElement::id);
            CHECK(element != elements.end());
            CHECK(std::get<MonoObject>(element->content).signal == (id == left ? SignalId{770} : SignalId{769}));
        }
    }
    const double initial = smooth_right ? 0.9978 : 0.0;
    CHECK(std::abs(first.frame->gain_smoothing(right) - initial) < 1e-12);
    CHECK(first.frame->gain_smoothing(left) == 0.0 && next.frame->gain_smoothing(right) == 0.0);
    CHECK(std::abs(next.frame->gain_smoothing(left) - 0.9999) < 1e-12);

#ifdef OOA_TEST_EAR_RENDERER
    const auto layout = make_layout(LayoutPreset::surround_5_1);
    auto setup = EarRenderer::create(layout, first.frame->data().info.sample_rate, epoch);
    CHECK(setup.renderer);
    const auto front = setup.renderer->process(*first.frame);
    const auto rear = setup.renderer->process(*next.frame);
    setup.renderer->reset(epoch);
    const auto fresh = setup.renderer->process(*next.frame);
    for (const auto* result : {&front, &rear, &fresh}) {
        CHECK(result->audio && result->audio->planes.size() == layout.size());
        for (const auto& plane : result->audio->planes) CHECK(plane.size() == length);
    }
    // Lambda operates once per PCM sample even with two samples per clock tick.
    constexpr double right_gain = 23170.0 / 32768;
    for (unsigned i = 0; i < length; ++i) {
        const double ramp = 1 - std::pow(initial, i + 1);
        const double decay = std::pow(0.9999, i + 1);
        const double moving = fixture::sample(1, length + i) / 32768.0;
        for (std::size_t c = 0; c < layout.size(); ++c) {
            const auto role = layout[c].role;
            double start = 0, target = 0, history = 0;
            if (role == SpeakerRole::front_right) start = ramp * right_gain * fixture::sample(0, i) / 32768;
            if (role == SpeakerRole::front_left) {
                start = fixture::sample(1, i) / 32768.0;
                history = decay * moving;
            }
            if (role == SpeakerRole::surround_right) target = right_gain * fixture::sample(0, length + i) / 32768;
            if (role == SpeakerRole::surround_left) target = (1 - decay) * moving;
            check_pcm(*front.audio, c, i, start);
            check_pcm(*rear.audio, c, i, target + history);
            check_pcm(*fresh.audio, c, i, target);
        }
    }
#endif
}

void prediction_boundaries() {
    Stream stream;
    const auto fixed = pair_metadata(32, 0, true);
    CHECK(stream.feed(true, {fixed}));
    const auto inherited = stream.feed(false, {}, 1024);
    CHECK(inherited && inherited.frame->data().elements.size() == 2);
    CHECK(at(inherited.frame->data().elements.front(), 2047).position.x < 0);
    CHECK(!stream.feed(false, {}, 2049));
    CHECK(!stream.feed(false, {}, 2048));
    CHECK(stream.feed(true, {fixed}));
    CHECK(!stream.feed(false, {}, 1024, epoch + 1));
    CHECK(stream.feed(true, {fixed}));
    stream.decoder.reset();
    CHECK(!stream.feed(false, {}, 1024));
    CHECK(!stream.feed(true, {fixed}, std::numeric_limits<std::int64_t>::max() - 1023));
}

void shared_waveform() {
    using enum dts_uhd_fixture::MultipointCase;
    for (const auto variant : {normal, duplicate_index, invalid_index, changed_count, missing_flags}) {
        const auto bytes = dts_uhd_fixture::multipoint(variant);
        DtsUhdDirectoryProbe probe;
        DtsUhdSceneDecoder decoder;
        const auto first = probe.probe_frame(bytes, true);
        CHECK(first.status == DtsProbeStatus::frame_ready);
        const auto sync = decoder.decode(first.frame, epoch, -512);
        CHECK(sync && sync.frame->data().planes.size() == 2 && sync.frame->data().elements.size() == 4);
        const auto second = probe.probe_frame(std::span(bytes).subspan(first.consumed_bytes), true);
        CHECK(second.status == DtsProbeStatus::frame_ready);
        const auto update = decoder.decode(second.frame, epoch, 0);
        if (variant != normal) {
            CHECK(!update && update.stage == DtsUhdSceneStage::metadata);
            if (variant == changed_count) CHECK(update.error == "unsupported_dts_uhd_source_count_change");
            else if (variant == missing_flags) CHECK(update.error == "short_dts_uhd_object_metadata");
            else CHECK(update.error == "invalid_dts_uhd_source_index");
            CHECK(decoder.decode(second.frame, epoch, 0).stage == DtsUhdSceneStage::timeline);
            continue;
        }
        CHECK(update && update.frame->data().planes.size() == 2 && update.frame->data().elements.size() == 4);
        const auto* shared = update.frame->plane(SignalId{770});
        CHECK(shared && shared->samples[0] == dts_uhd_fixture::sample(1, 512) / 32768.0f);
        for (unsigned i = 0; i < 3; ++i) {
            const auto& before = sync.frame->data().elements[i];
            const auto& after = update.frame->data().elements[i + 1];
            CHECK(before.id == ElementId{1793 + i} && before.id == after.id);
            CHECK(update.frame->plane(std::get<MonoObject>(after.content).signal) == shared);
            CHECK(at(before, -1).position.y > 0.0 && (at(after, 0).position.y > 0.0) == (i == 1));
        }
    }
}

void presentation_dependencies() {
    using namespace dts_uhd_fixture::group_data;
    // The lowest AP consists of a static group and two static sources.
    // Selecting only the group routes the second source through its mask.
    auto base = header(false, {7, 11, 224});
    base.put(1, 0); // Nonselectable: only the studio flag.
    source(base, 0, {100});
    source(base, 1, {140});
    base.put(2, 0b10);
    members(base, {7, 11}, 2);
    base.put(1, 0);
    const auto top = [](unsigned index, unsigned object, bool sync = true) {
        Bits b;
        b.put(8, 1);
        uhd_fixture::variable(b, index, {0, 2, 4, 4});
        b.put(4, 0);
        id(b, object);
        if (sync) b.put(6, 0);
        source(b, 0, {120});
        return b.data;
    };
    std::vector<uhd_fixture::Presentation> aps(2);
    aps[0].selectable = false;
    aps[1].dependencies = aps[1].explicit_lists = 1;
    aps[1].object_masks[0] = 4;
    const auto packet = [&](bool sync, std::vector<Bytes> metadata) {
        auto [common, set] = dts_uhd_fixture::xll(512);
        return uhd_fixture::frame(sync, std::move(metadata),
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}}, true, 512, 2, 0, aps, true);
    };
    Stream stream;
    const auto main = top(1, 15);
    auto first = stream.decode(packet(true, {main, {0}, base.data, {2, 0x77}}), 0);
    CHECK(first && first.presentation_index == 1 && first.presentation_mask == 3);
    CHECK(first.metadata.groups.size() == 1 && first.metadata.groups.front().active);
    CHECK(first.frame->data().elements.size() == 2);
    CHECK(first.frame->data().elements.front().id == ElementId{1 + 256 * 11});
    aps[1].updates = 1;
    aps[1].object_masks[0] = 0;
    auto next = stream.decode(packet(false, {}), 512);
    CHECK(next && next.metadata.groups.front().active && next.frame->data().elements.size() == 2);
    auto cleared = stream.decode(packet(true, {base.data, main}), 1024);
    CHECK(cleared && !cleared.metadata.groups.front().active && cleared.frame->data().elements.size() == 1);
    CHECK(cleared.frame->data().elements.front().id == ElementId{1 + 256 * 15});

    CHECK(stream.decode(packet(true, {main, main}), 0).error == "unsupported_dts_uhd_split_presentation");
    CHECK(stream.decode(packet(true, {base.data, top(2, 15)}), 0).error == "invalid_dts_uhd_presentation_index");
    CHECK(stream.decode(packet(true, {base.data, top(1, 7)}), 0).error == "duplicate_dts_uhd_object");
    CHECK(stream.decode(packet(false, {}), 512).stage == DtsUhdSceneStage::timeline);

    // A selectable dependency's own dependencies belong to that other mix.
    aps.resize(3);
    aps[2].dependencies = 2;
    DtsUhdSceneDecoder second({}, DtsUhdIndexWidth::automatic, DtsUhdScale::strict, 1);
    const auto bytes = packet(true, {top(2, 21), main, base.data});
    auto directory = stream.probe.probe_frame(bytes, true);
    CHECK(directory.status == DtsProbeStatus::frame_ready);
    auto pair = second.decode(directory.frame, epoch, 0);
    CHECK(pair && pair.presentation_mask == 6 && pair.metadata.groups.empty());
    CHECK(pair.frame->data().planes.size() == 1 && pair.frame->data().elements.size() == 2);

    // Table 6-2: the body of an unrelated AP can require an unsupported
    // rendering profile. Its header and ID list still enter the catalogue.
    auto foreign = top(2, 21);
    foreign.resize(4); // 25 bits through object 21, then four scale flags.
    foreign.back() |= 4; // Distributed static metadata.
    const auto separate = packet(true, {foreign, {0x7f}, main, base.data});
    auto chosen = stream.decode(separate, 0);
    CHECK(chosen && chosen.presentation_index == 1);
    CHECK(stream.decode(packet(true, {main, foreign, base.data, top(2, 27)}), 0));
    std::bitset<256> ids;
    ids.set(15);
    DtsUhdSceneDecoder explicit_ids(ids);
    directory = stream.probe.probe_frame(separate, true);
    auto by_id = explicit_ids.decode(directory.frame, epoch, 0);
    CHECK(by_id && by_id.presentation_mask == 2 && by_id.catalogue_ids[21]);
    CHECK(by_id.frame->data().elements.size() == 1 && by_id.frame->data().planes.size() == 2);
    ids.set(21);
    CHECK(DtsUhdSceneDecoder(ids).decode(directory.frame, epoch, 0).error ==
          "unsupported_dts_uhd_distributed_metadata");

    // A newly requested payload cannot inherit a skipped AP's history.
    const auto valid = packet(true, {base.data, main, top(2, 21)});
    directory = stream.probe.probe_frame(valid, true);
    DtsUhdSceneDecoder late_reader(std::bitset<256>().set(23));
    CHECK(late_reader.decode(directory.frame, epoch, 0));
    const auto late = packet(false, {top(2, 23, false)});
    directory = stream.probe.probe_frame(late, true);
    CHECK(directory.status == DtsProbeStatus::frame_ready);
    CHECK(late_reader.decode(directory.frame, epoch, 512).error == "unsupported_dts_uhd_late_presentation");

    // Exercise the high mask bit and all 31 direct dependencies at once.
    aps.assign(32, {});
    std::vector<Bytes> bodies;
    for (unsigned i = 31; i > 0; --i) bodies.push_back(top(i, 32 + i));
    aps[0].selectable = false;
    aps.back().dependencies = 0x7fffffffu;
    bodies.push_back(base.data);
    const auto many = packet(true, bodies);
    directory = stream.probe.probe_frame(many, true);
    CHECK(directory.status == DtsProbeStatus::frame_ready);
    auto last = DtsUhdSceneDecoder({}, DtsUhdIndexWidth::automatic, DtsUhdScale::strict, 30)
                    .decode(directory.frame, epoch, 0);
    CHECK(last && last.presentation_index == 31 && last.presentation_mask == UINT32_MAX);
    CHECK(last.frame->data().planes.size() == 2 && last.frame->data().elements.size() == 31);

    aps.resize(1);
    auto sole = stream.decode(packet(true, {base.data}), 0);
    CHECK(sole && !sole.selectable_mask && sole.presentation_index == 0 && sole.presentation_mask == 1);
}

void rejected_bindings() {
    Stream stream;
    CHECK(stream.feed(true, {pair_metadata(16)}).error == "unsupported_dts_uhd_object_radius");
    CHECK(stream.feed(true, {pair_metadata(32, {})}).error == "unsupported_dts_uhd_object_smoothing");
    CHECK(stream.feed(true, {pair_metadata()}, 0, epoch, 4).error == "missing_dts_uhd_object_waveform");
    // IDs 9 and 5 both point to the second waveform in chunk 3.
    // Two references still leave the first waveform unassigned.
    CHECK(stream.feed(true, {{1, 0x0a, 0x4a, 5, 0xdd, 8, 0x80, 0x0c, 0x0b, 0xba, 0x11, 0, 0x18, 0}}).error ==
          "unbound_dts_uhd_waveform");
    // One source mapped to the second waveform leaves the first unassigned.
    CHECK(stream.feed(true, {{1, 2, 0x40, 0xbb, 0xa1, 0x10, 0x0b, 0x27, 0x6b, 0x8c, 0x60, 0}}).error ==
          "unbound_dts_uhd_waveform");
    const auto predicted = stream.feed(false, {{1, 2, 0x70}}, 1024);
    CHECK(!predicted && predicted.error == "dts_uhd_scene_sync_required");
    CHECK(stream.feed(true, {pair_metadata()}));
}
} // namespace

int main() try {
    timed_sources(0, 0.0);
    timed_sources(31, 0.9999);
    using dts_uhd_fixture::Rate;
    for (auto rate : {Rate{0, 0, 2}, Rate{1, 0, 6}, Rate{2, 0, 12},
                      Rate{0, 1, 3}, Rate{1, 1, 7}, Rate{2, 1, 13}})
        smoothing_transition(rate);
    smoothing_transition({}, false); // Both sources start with immediate steps.
    prediction_boundaries();
    shared_waveform();
    presentation_dependencies();
    rejected_bindings();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
