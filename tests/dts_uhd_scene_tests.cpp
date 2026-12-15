// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_multipoint.hpp"
#include "fixtures/dts_uhd_enhanced.hpp"
#include "fixtures/dts_uhd_interaction.hpp"
#include "fixtures/dts_uhd_static.hpp"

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
    // Lambda operates once per PCM sample at every supported clock multiplier.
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

    // Tables 6-2 and 7-2 pass the dependent AP mask to each chunk.
    // The same LSB selects each chunk's first packed object.
    const auto dependent = [](unsigned first_id, unsigned second_id, unsigned signal) {
        auto b = header(false, {first_id, second_id});
        b.put(1, 0);
        source(b, signal, {100});
        source(b, signal, {140});
        return b.data;
    };
    aps[1].object_masks[0] = 1;
    const auto paired = stream.decode(packet(true, {dependent(7, 8, 0), main, dependent(9, 10, 1)}), 0);
    CHECK(paired && paired.frame->data().elements.size() == 3);
    CHECK(paired.frame->data().elements[0].id == ElementId{1 + 256 * 7});
    CHECK(paired.frame->data().elements[1].id == ElementId{1 + 256 * 9});
    aps[1].object_masks[0] = 0;

    CHECK(stream.decode(packet(true, {base.data, main, main}), 0).error == "duplicate_dts_uhd_object");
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

    // Table 6-2: a truncated static header in an unrelated AP leaves
    // its packed object IDs available for the catalogue.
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
          "short_dts_uhd_object_metadata");

    // A new ID can join a previously dormant AP between syncs.
    const auto valid = packet(true, {base.data, main, top(2, 21)});
    directory = stream.probe.probe_frame(valid, true);
    DtsUhdSceneDecoder late_reader(std::bitset<256>().set(23));
    CHECK(late_reader.decode(directory.frame, epoch, 0));
    const auto late = packet(false, {top(2, 23, false)});
    directory = stream.probe.probe_frame(late, true);
    CHECK(directory.status == DtsProbeStatus::frame_ready);
    const auto joined = late_reader.decode(directory.frame, epoch, 512);
    CHECK(joined && joined.presentation_mask == 4 && joined.frame->data().elements.size() == 1);
    CHECK(joined.frame->data().elements.front().id == ElementId{1 + 256 * 23});
    // The same late definition follows a sync with truncated distributed
    // parameters. The earlier frame can play, but AP 2 cannot be reconstructed.
    directory = stream.probe.probe_frame(separate, true);
    CHECK(late_reader.decode(directory.frame, epoch, 0));
    directory = stream.probe.probe_frame(late, true);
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

// One 0x01 header per chunk. Repeated headers describe the same packet
// even when the partition order changes or multiple APs interleave.
Bits static_chunk(unsigned ap, unsigned object, bool sync, std::span<const std::uint8_t> bytes,
                  unsigned packets = 2, bool update = true) {
    Bits md;
    md.put(8, 1);
    uhd_fixture::variable(md, ap, {0, 2, 4, 4});
    md.put(4, 0);
    dts_uhd_fixture::group_data::id(md, object);
    if (sync) {
        md.put(5, 1);
        uhd_fixture::variable(md, packets - 1, {0, 6, 9, 12});
        uhd_fixture::variable(md, static_cast<unsigned>(bytes.size()) - 3, {5, 7, 9, 11});
        if (packets > 1) md.put(1, update);
    }
    for (auto v : bytes) md.put(8, v);
    if (sync) {
        md.put(1, 1); md.put(4, 6); md.put(4, 3); md.put(3, 2); // Reference studio, after payload.
        dts_uhd_fixture::group_data::source(md, ap, {120}, 60, false);
    } else md.put(5, 0b11000);
    return md;
}

void static_partitions() {
    const auto a = dts_uhd_fixture::static_data::nominal();
    const auto b = dts_uhd_fixture::static_data::extended();
    const auto body = [](unsigned ap, unsigned id, const Bytes& data, unsigned packet, bool update = true) {
        const auto width = data.size() / 2;
        return static_chunk(ap, id, packet == 0, std::span(data).subspan(packet * width, width), 2, update).data;
    };
    const auto packet = [](bool sync, std::vector<Bytes> chunks) {
        auto [common, set] = dts_uhd_fixture::xll();
        std::vector<uhd_fixture::Presentation> aps(2);
        aps[1].dependencies = 1;
        return uhd_fixture::frame(sync, std::move(chunks),
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}}, true, 512, 2, 0, aps, true);
    };
    Stream stream;
    stream.decoder = DtsUhdSceneDecoder({}, {}, {}, 1);
    const auto first = packet(true, {body(1, 15, b, 0), body(0, 7, a, 0), body(0, 11, a, 0)});
    const auto second = packet(false, {body(0, 11, a, 1), body(1, 15, b, 1), body(0, 7, a, 1)});
    for (unsigned i = 0; i < 2; ++i) {
        const auto frame = stream.decode(i ? second : first, 512 * i);
        CHECK(frame && frame.frame->data().elements.size() == 3);
        const auto& rows = frame.metadata.static_metadata;
        CHECK(rows.size() == 2 && rows[0].presentation_index == 0 && rows[1].presentation_index == 1);
        CHECK(rows[0].packets_received == i + 1 && rows[1].packets_received == i + 1);
        CHECK(rows[0].complete == bool(i) && rows[1].complete == bool(i));
        CHECK(rows[0].measurements[0].integrated_loudness == -24 && rows[1].measurements[0].integrated_loudness == -23);
        CHECK(frame.metadata.studios.size() == 2 && frame.metadata.studios[0].radius_m == 9);
    }
    // Disjoint APs have distinct caches. The first fragment of an unchanged
    // block keeps all prior measurements, even after repartitioning.
    const auto repeat = packet(true, {body(0, 7, a, 0, false), body(1, 15, b, 0, false)});
    const auto resume = stream.decode(repeat, 1024);
    CHECK(resume && resume.metadata.static_metadata[0].reused && resume.metadata.static_metadata[1].reused);
    CHECK(resume.metadata.static_metadata[0].measurements.size() == 3);
    CHECK(resume.metadata.static_metadata[1].profiles[0].curve_code == 11482);

    // Repeated payloads must agree even when object selection skips a body.
    const auto changed = packet(true, {body(1, 15, b, 0), body(0, 7, a, 0), body(0, 11, b, 0)});
    CHECK(stream.decode(changed, 1536).error == "unsupported_dts_uhd_conflicting_static_metadata");
    const auto recovered = stream.decode(repeat, 2048);
    CHECK(recovered && !recovered.metadata.static_metadata[0].complete && !recovered.metadata.static_metadata[1].reused);
    auto other = a;
    other[3] ^= 1;
    const auto bad = packet(false, {body(0, 11, other, 1), body(1, 15, b, 1), body(0, 7, a, 1)});
    stream.decoder = DtsUhdSceneDecoder(std::bitset<256>().set(7));
    const auto selected = stream.decode(first, 0);
    CHECK(selected && selected.metadata.static_metadata.size() == 1);
    CHECK(stream.decode(bad, 512).error == "unsupported_dts_uhd_conflicting_static_metadata");
}

void static_packet_bounds() {
    DtsUhdObjects parser;
    auto bytes = dts_uhd_fixture::static_data::nominal();
    const auto part = std::span<const std::uint8_t>(bytes).first(3);
    const auto sync = static_chunk(0, 7, true, part);
    CHECK(parser.parse(sync.data, true, 512));
    CHECK(parser.parse({}, false, 512).error == "missing_dts_uhd_static_packet");
    CHECK(parser.parse(sync.data, true, 512));
    const auto cut = static_chunk(0, 7, false, part.first(1));
    CHECK(parser.parse(cut.data, false, 512).error == "short_dts_uhd_static_packet");
    CHECK(parser.parse(cut.data, false, 512).error == "dts_uhd_object_sync_required");
    // Declared length ends before the final curve, even though valid
    // object bits and the containing chunk's byte alignment follow it.
    const auto short_block = static_chunk(0, 7, true, part, 1);
    CHECK(parser.parse(short_block.data, true, 512).error == "short_dts_uhd_static_metadata");

    // The last threshold bit is bit 417 of the largest defined block.
    // Split it over two packets and include a nonzero reserved suffix.
    Bits longest;
    longest.put(5, 15);
    for (unsigned i = 0; i < 16; ++i) {
        longest.put(6, 28);
        longest.put(5, i + 1);
        longest.put(4, 4);
    }
    longest.put(1, 0);
    for (unsigned i = 0; i < 3; ++i) {
        longest.put(5, 31);
        longest.put(15, 22679);
        longest.put(1, 1);
        longest.put(30, 0);
        longest.put(6, 63);
    }
    longest.data.resize(54, 0xff);
    const auto full = std::span<const std::uint8_t>(longest.data);
    const auto preview = parser.parse(static_chunk(0, 7, true, full.first(27)).data, true, 512);
    CHECK(preview && preview.static_metadata.front().measurements.size() == 1);
    const auto resolved = parser.parse(static_chunk(0, 7, false, full.last(27)).data, false, 512);
    CHECK(resolved && resolved.static_metadata.front().measurements.size() == 16);
    const auto& high = resolved.static_metadata.front().profiles[2];
    CHECK(high.curve_code == 22679 && high.smoothing_parameters.back() == 0.001);

    // The valid fields end long before the reserved suffix. The object
    // must remain readable while the packet counter continues to advance.
    bytes.resize(2722, 0xab);
    const auto wide = static_chunk(0, 7, true, bytes, 4673);
    const auto biggest = parser.parse(wide.data, true, 512);
    CHECK(biggest && biggest.sources.size() == 1 && biggest.static_metadata[0].packet_count == 4673);
    CHECK(biggest.static_metadata[0].packet_bytes == 2722 && !biggest.static_metadata[0].complete);
    const auto hold = static_chunk(0, 7, false, bytes);
    const auto next = parser.parse(hold.data, false, 512);
    CHECK(next && next.sources[0].active && next.static_metadata[0].packets_received == 2);
    const auto complete = parser.parse(static_chunk(0, 7, true, bytes, 1).data, true, 512);
    CHECK(complete && complete.static_metadata[0].profiles[1].curve_index == 5);
    CHECK(complete.sources[0].waveform_index == 0 && complete.studios[0].aspect_ratio == 2);
}

void metadata_partitions() {
    using namespace dts_uhd_fixture::group_data;
    Stream stream;
    const auto packet = [](bool sync, std::vector<Bytes> metadata) {
        auto [common, set] = dts_uhd_fixture::xll();
        return uhd_fixture::frame(sync, std::move(metadata),
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}}, true, 512, 2, 0, {{}}, true);
    };

    auto left = header(true, {7, 224});
    source(left, 0, {100});
    left.put(2, 1); members(left, {7}, 1); left.put(1, 0);
    auto right = header(true, {11});
    source(right, 1, {140});
    CHECK(stream.decode(packet(true, {left.data, right.data}), 0));
    // An omitted member keeps its binding when only the group is updated.
    auto group = header(false, {224});
    group.put(5, 0b10100);
    const auto next = stream.decode(packet(false, {group.data}), 512);
    CHECK(next && next.frame->data().elements.size() == 1);
    CHECK(next.frame->data().elements.front().id == ElementId{1 + 256 * 11});
    auto moved = header(false, {224});
    moved.put(2, 3); members(moved, {11}, 1); moved.put(1, 0);
    CHECK(stream.decode(packet(false, {moved.data}), 1024).error == "unsupported_dts_uhd_group_partition");

    auto cross = header(true, {225});
    cross.put(2, 3); members(cross, {7}, 1); cross.put(1, 0);
    CHECK(stream.decode(packet(true, {left.data, cross.data, right.data}), 0).error ==
          "invalid_dts_uhd_group_reference");

    const auto scaled = [](unsigned object, unsigned wave, unsigned code) {
        auto b = header(false, {object});
        b.put(1, 1); b.put(5, code); b.put(5, 0);
        source(b, wave, {120});
        return b.data;
    };
    Stream diagnostic;
    const auto gains = packet(true, {scaled(7, 0, 19), scaled(11, 1, 19)});
    auto parsed = diagnostic.probe.probe_frame(gains, true);
    const auto scene = diagnostic.decoder.inspect_unscaled(parsed.frame, epoch, 0);
    CHECK(scene && scene.metadata.presentation_scale && scene.metadata.presentation_scale->at(0) == 19);
    CHECK(stream.decode(packet(true, {scaled(7, 0, 19), scaled(11, 1, 25)}), 0).error ==
          "unsupported_dts_uhd_conflicting_scales");
    CHECK(stream.decode(packet(true, {scaled(7, 0, 19), right.data}), 0).error ==
          "unsupported_dts_uhd_conflicting_scales");

    // An explicitly selected object has no dependency on the other
    // chunk's ambiguous type 7 convention. A later merged payload with
    // an unresolved predictor must not be read as a fresh registration.
    auto ambiguous = header(true, {7});
    dts_uhd_fixture::ambiguous_source(ambiguous);
    auto target = header(true, {13});
    source(target, 0, {100}, 60, false);
    const auto isolated = packet(true, {target.data, ambiguous.data});
    CHECK(stream.decode(isolated, 0).error == "unsupported_dts_uhd_source_index_width");
    Stream selected;
    selected.decoder = DtsUhdSceneDecoder(std::bitset<256>().set(13));
    auto selection = selected.decode(isolated, 0);
    CHECK(selection && selection.frame->data().elements.size() == 1 && selection.catalogue_ids[7]);
    CHECK(selection.frame->data().elements[0].id == ElementId{1 + 256 * 13});
    auto hold = header(false, {13});
    hold.put(5, 0b11000);
    auto foreign = header(false, {7});
    foreign.put(5, 0b11000);
    selection = selected.decode(packet(false, {foreign.data, hold.data}), 512);
    CHECK(selection && selection.frame->data().elements.size() == 1);
    auto combined = header(false, {7, 13});
    combined.put(5, 0b11000); combined.put(5, 0b11000);
    CHECK(selected.decode(packet(false, {combined.data}), 1024).error == "unsupported_dts_uhd_object_history");
    CHECK(selected.decode(packet(true, {target.data, right.data}), 0));

    // Selecting 15 leaves group 224 silent. Its dynamic members still
    // have to survive when the decoder skips an unrelated type 7 chunk.
    auto independent = header(true, {15});
    source(independent, 0, {100});
    auto tree = header(true, {7, 11, 224});
    source(tree, 0, {100}, 60, false);
    source(tree, 1, {140}, 60, false);
    tree.put(2, 3); members(tree, {7, 11}, 3); tree.put(1, 0);
    auto members_held = header(false, {7, 11});
    members_held.put(5, 0b11000); members_held.put(5, 0b11000);
    auto unrelated = header(false, {13});
    dts_uhd_fixture::ambiguous_source(unrelated);
    selected.decoder = DtsUhdSceneDecoder(std::bitset<256>().set(15));
    CHECK(selected.decode(packet(true, {independent.data, tree.data}), 0));
    const auto retained = selected.decode(packet(false, {members_held.data, unrelated.data}), 512);
    CHECK(retained && retained.metadata.sources.size() == 3 && retained.catalogue_ids[13]);
    CHECK(retained.frame->data().elements.size() == 1);
    CHECK(retained.frame->data().elements.front().id == ElementId{1 + 256 * 15});

    // Type 7 width is first resolved in the *second* predictive chunk.
    // Retrying with the wider index must replay the first registration too.
    auto triplet = header(true, {7});
    source(triplet, 1, {100, 120, 140}, 60, false, true, 6);
    auto fixed = header(true, {11});
    source(fixed, 0, {120});
    CHECK(stream.decode(packet(true, {triplet.data, fixed.data}), 0));
    auto added = header(false, {5});
    source(added, 0, {100});
    auto update = header(false, {7});
    update.put(3, 7); update.put(1, 0); update.put(3, 0); // Hold gain, update a single point.
    update.put(2, 2); update.put(1, 1); update.put(5, 12); update.put(1, 0);
    update.put(2, 1);
    const auto changed = stream.decode(packet(false, {added.data, update.data}), 512);
    CHECK(changed && changed.metadata.index_width == DtsUhdIndexWidth::count);
    CHECK(changed.metadata.sources.size() == 5 && changed.metadata.sources[0].object_id == 5);
    CHECK(changed.metadata.sources[2].smoothing_code == 12 && changed.metadata.sources[2].points[0].active);
}

void reference_studios() {
    using namespace dts_uhd_fixture::group_data;
    // The selected AP and its nonselectable dependency can describe
    // different physical rooms. Both objects remain on the unit sphere.
    const auto part = [](unsigned ap, unsigned wave, unsigned radius, unsigned angle, unsigned ratio) {
        Bits b;
        b.put(8, 1);
        uhd_fixture::variable(b, ap, {0, 2, 4, 4});
        b.put(4, 0);
        id(b, wave ? 11 : 7);
        if (ap) b.put(5, 0); // Scale and distributed flags only in the selectable AP.
        b.put(1, radius != 0);
        if (radius) {
            b.put(4, radius - 3);
            b.put(4, (angle - 30) / 10);
            b.put(3, ratio);
        }
        dts_uhd_fixture::enhanced_data::object(b, dts_uhd_fixture::Enhanced::width, 0, 0, true, wave, true);
        dts_uhd_fixture::enhanced_data::direction(b, wave ? 140 : 100, true);
        b.put(2, 3); b.put(5, 0); b.put(1, 0);
        return b.data;
    };
    std::vector<uhd_fixture::Presentation> aps(2);
    aps[0].selectable = false;
    aps[1].dependencies = 1;
    const auto packet = [&](bool sync, std::vector<Bytes> md) {
        auto [common, set] = dts_uhd_fixture::xll();
        return uhd_fixture::frame(sync, std::move(md),
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}}, true, 512, 2, 0, aps, true);
    };
    Stream stream;
    const auto main = part(1, 1, 3, 30, 0);
    const auto base = part(0, 0, 18, 180, 3);
    const auto initial = stream.decode(packet(true, {main, base}), 0);
    const std::vector<DtsUhdStudio> rooms{{0, 18, 180, 3}, {1, 3, 30, 0}};
    CHECK(initial && initial.metadata.studios == rooms);
    CHECK(initial.metadata.sources[0].points[0].radius == 1.0);
    CHECK(initial.metadata.sources[1].points[0].radius == 1.0);
    const auto held = stream.decode(packet(false, {}), 512);
    CHECK(held && held.metadata.studios == rooms);
    const auto implicit = stream.decode(packet(true, {part(0, 0, 0, 0, 0), part(1, 1, 0, 0, 0)}), 1024);
    CHECK(implicit && implicit.metadata.studios.empty());
    const auto check = [](const DtsUhdSceneResult& scene, unsigned id, double width, double ratio) {
        const auto& elements = scene.frame->data().elements;
        const auto it = std::ranges::find(elements, ElementId{1 + 256 * id}, &SceneElement::id);
        CHECK(it != elements.end() && it->point_geometry && it->point_geometry->screen);
        const auto& screen = *it->point_geometry->screen;
        CHECK(screen.width_azimuth == width && screen.aspect_ratio == ratio);
    };
    for (const auto* result : {&initial, &held}) {
        check(*result, 7, 180, 1.9);
        check(*result, 11, 30, 1.85);
    }
    check(implicit, 7, 50, 2.39);
    check(implicit, 11, 50, 2.39);
    const auto mixed = stream.decode(packet(true, {part(0, 0, 0, 0, 0), main}), 1536);
    CHECK(mixed);
    check(mixed, 7, 50, 2.39);
    check(mixed, 11, 30, 1.85);
    for (unsigned ratio = 4; ratio <= 7; ++ratio)
        CHECK(stream.decode(packet(true, {main, part(0, 0, 8, 50, ratio)}), 0).error ==
              "unsupported_dts_uhd_studio_aspect_ratio");

    aps.resize(1);
    const auto omitted = part(0, 1, 0, 0, 0);
    const auto same = stream.decode(packet(true, {omitted, part(0, 0, 8, 50, 1)}), 0);
    CHECK(same && same.metadata.studios.size() == 1 && same.metadata.studios[0] == DtsUhdStudio{});
    CHECK(stream.decode(packet(true, {base, omitted}), 0).error == "unsupported_dts_uhd_conflicting_studios");
    CHECK(stream.decode(packet(true, {part(0, 1, 18, 180, 2), base}), 0).error ==
          "unsupported_dts_uhd_conflicting_studios");
}

// Basic renderer metadata has no auxiliary endpoint. At 96 kHz each
// 512-tick period covers 1,024 samples in the decoded frame.
void basic_radius() {
    for (auto [code, radius] : {std::pair{0u, 0.0}, {16u, 0.5}, {32u, 1.0}, {63u, 16.015625}}) {
        auto [common, set] = dts_uhd_fixture::xll(2048, 0, 13);
        const auto bytes = uhd_fixture::frame(true, {pair_metadata(code)},
            {{2, 0x40, std::move(common)}, {3, 0x41, std::move(set)}}, true, 1024, 2, 1);
        const auto result = Stream{}.decode(bytes, -1024);
        CHECK(result && result.frame->data().elements.size() == 2);
        const auto& first = result.frame->data().elements.front();
        CHECK(!first.point_controls && !result.frame->data().elements.back().point_geometry);
        CHECK(first.point_geometry.has_value() == (radius != 1.0));
        if (!first.point_geometry) continue;
        const auto& ranges = first.point_geometry->radii;
        CHECK(ranges.size() == 2);
        for (unsigned i = 0; i < 2; ++i) {
            CHECK(ranges[i].begin == 1024 * i && ranges[i].end == 1024 * (i + 1));
            CHECK(ranges[i].radius == radius && ranges[i].radius_aux == radius);
        }
    }
}

Stream adjusted(DtsUhdAdjustment control, std::bitset<256> selected = {}) {
    // The decoder owns its controls after this local copy expires.
    return {{}, DtsUhdSceneDecoder(selected, DtsUhdIndexWidth::automatic, DtsUhdScale::strict,
                                   std::nullopt, DtsUhdNewPoints::strict, DtsUhdBedOrder::strict,
                                   std::span(&control, 1))};
}

void object_interaction() {
    using enum dts_uhd_fixture::Interaction;
    using dts_uhd_fixture::interaction_frame;
    // The same analytic waveform reaches C in all three authored variants.
    // A leftward adjustment of +30 degrees routes the entire signal to FL.
    const auto verify = [](Stream stream, dts_uhd_fixture::Interaction kind, double gain, bool left) {
#ifdef OOA_TEST_EAR_RENDERER
        auto setup = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, epoch);
        CHECK(setup.renderer);
#endif
        for (unsigned au = 0; au < 3; ++au) {
            const unsigned start = au * 1024;
            const auto result = stream.decode(interaction_frame(kind, au), start);
            CHECK(result && result.metadata.properties.size() == 1);
            const auto& object = result.metadata.properties.front();
            CHECK(object.object_id == 7 && object.presentation_index == 0);
            CHECK(object.object_type == 6 && object.importance == 5);
            if (kind == adjustable) {
                CHECK((object.loudness == DtsUhdLoudness{0, -61, true, false}));
                CHECK((object.interaction == DtsUhdInteraction{true, 12, 200, 45, 30}));
            } else {
                CHECK(!object.interaction);
                if (kind == loudness) CHECK((object.loudness == DtsUhdLoudness{63, 0, false, true}));
                else CHECK(!object.loudness);
            }
            const auto& data = result.frame->data();
            CHECK(data.elements.size() == 1 && data.elements.front().id == ElementId{1793});
            const auto* signal = result.frame->plane(SignalId{769});
            CHECK(signal && signal->samples.size() == 1024);
            for (const auto t : {start, start + 512}) {
                const auto state = at(data.elements.front(), t);
                CHECK(std::abs(state.gain - gain) < 1e-12);
                CHECK(std::abs(state.position.x - (left ? -0.5 : 0.0)) < 1e-12);
                CHECK(std::abs(state.position.y - (left ? std::sqrt(0.75) : 1.0)) < 1e-12);
            }
#ifdef OOA_TEST_EAR_RENDERER
            const auto rendered = setup.renderer->process(*result.frame);
            CHECK(rendered.audio && rendered.audio->planes.size() == 6);
            const auto target = left ? SpeakerRole::front_left : SpeakerRole::centre;
#endif
            for (unsigned t = 0; t < 1024; ++t) {
                const auto sample = (t % 2 ? -1.0 : 1.0) * (1000 + start + t) / 32768;
                CHECK(signal->samples[t] == sample);
#ifdef OOA_TEST_EAR_RENDERER
                for (unsigned c = 0; c < 6; ++c)
                    check_pcm(*rendered.audio, c, t, rendered.audio->layout[c].role == target ? sample * gain : 0.0);
#endif
            }
        }
    };
    for (const auto kind : {plain, loudness, adjustable}) verify({}, kind, 1.0, false);
    verify(adjusted({7, -6, 30, 0}), adjustable, std::pow(10.0, -0.3), true);
    verify(adjusted({7, -200}), adjustable, 0.0, false);
    verify(adjusted({11, -6, 30, 0}), loudness, 1.0, false); // Absent ID.

    const auto sync = interaction_frame(adjustable, 0);
    for (const auto sign : {1.0, -1.0}) {
        const auto result = adjusted({7, 12, sign * 45, sign * 30}).decode(sync, 0);
        CHECK(result && result.frame->data().elements.size() == 1);
        const auto state = at(result.frame->data().elements.front(), 0);
        CHECK(std::abs(state.position.x + sign * std::sqrt(0.375)) < 1e-12);
        CHECK(std::abs(state.position.z - sign * 0.5) < 1e-12);
        CHECK(std::abs(state.gain - std::pow(10.0, 0.6)) < 1e-12);
        CHECK(adjusted({7, 0, sign * 46, 0}).decode(sync, 0).error == "dts_uhd_adjustment_out_of_range");
        CHECK(adjusted({7, 0, 0, sign * 31}).decode(sync, 0).error == "dts_uhd_adjustment_out_of_range");
    }
    // A pure pitch request cannot reverse the azimuth through a pole.
    for (const auto sign : {1.0, -1.0}) {
        const auto pole = adjusted({7, 0, 0, sign * 120}).decode(interaction_frame(adjustable, 0, true), 0);
        CHECK(pole && std::abs(at(pole.frame->data().elements.front(), 0).position.z - sign) < 1e-12);
    }
    // A new sync replaces the interactive definition, even for the same ID.
    auto stream = adjusted({7, -6});
    CHECK(stream.decode(sync, 0));
    CHECK(stream.decode(interaction_frame(loudness, 0), 1024).error == "dts_uhd_adjustment_not_interactive");

    // ID 7 is present but excluded by the listener's selection.
    auto selected = adjusted({7, -6}, std::bitset<256>{}.set(11));
    const auto other = selected.decode(dts_uhd_fixture::frame(512), 0);
    CHECK(other && other.frame->data().elements.size() == 1);
    const auto& element = other.frame->data().elements.front();
    CHECK(element.id == ElementId{1 + 256 * 11} && at(element, 0).gain == 23170.0 / 32768);
}

void rejected_bindings() {
    Stream stream;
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
                      Rate{0, 1, 3}, Rate{1, 1, 7}, Rate{2, 1, 13},
                      Rate{0, 2, 4}, Rate{1, 2, 8}, Rate{2, 2, 14}})
        smoothing_transition(rate);
    smoothing_transition({}, false); // Both sources start with immediate steps.
    prediction_boundaries();
    shared_waveform();
    presentation_dependencies();
    metadata_partitions();
    static_partitions();
    static_packet_bounds();
    reference_studios();
    basic_radius();
    object_interaction();
    rejected_bindings();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
