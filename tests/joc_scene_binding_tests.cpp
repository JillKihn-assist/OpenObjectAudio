// SPDX-License-Identifier: Apache-2.0
#include <ooa/joc_scene_binding.hpp>
#include OOA_TEST_ETSI_HEADER

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <numbers>
#include <random>
#include <set>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using S = JocBindingStatus;
using Role = SpeakerRole;
using ooa::etsi_ts103420::prot64;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + " " #x); } while (false)

// Self-authored v0 payloads. Two dynamics at (8,5) and (18,5) in coarse X/Y,
// with gains +1/-6 dB. The swapped packet exchanges both property sets.
constexpr auto normal = "03046c00051d205804094a42c02000";
constexpr auto swapped = "03046c00052948580408e902c02000";
constexpr auto with_lfe = "05847000051d25290b00810b70580400";
// Standard L/R/LFE, second bed L/R, ISF M1/M2/M3/U1, one dynamic.
constexpr auto mixed = "127c202a00800442400028e9292164749490b23a4a48591dbc580400";
// so=18, bo=3/8/10, ramp=512/2048/0. First dynamic inactive at bo=8.
// A second, unknown id=13 element contains discard=0, seven payload bits 0x5b.
constexpr auto pulse = "030843c5241a47f28a3a40b008231d440b00812948580406529216010194a48580400d02d8";
constexpr auto maximum = "030470be3fff47481601025290b00800"; // so=31, bo=63, ramp=2048
constexpr auto zero_start = "03046c000d1d205804094a42c02000"; // start=0, ramp=512
constexpr auto duplicates = "03086c00051d205804094a42c020003600028e902c0204a521601000";
constexpr auto tail_event = "03047006581051d205804094a42c0200"; // bo=50, ramp=32

OamdFrame metadata(OamdDecoder& decoder, std::string_view hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
    auto result = decoder.decode({bytes, 0, bytes.size() * 8});
    CHECK(result.error == OamdError::none && result.consumed_bits == bytes.size() * 8);
    return std::move(result.frame);
}

OamdFrame metadata(std::string_view hex = normal) {
    OamdDecoder decoder;
    return metadata(decoder, hex);
}

JocBindingOrigin source(std::int64_t start, std::optional<std::uint16_t> offset = {}) {
    JocBindingOrigin origin;
    origin.owner = {7, 48000, start, 1536, {}};
    origin.access_unit = 4321;
    origin.source_byte_offset = 83456;
    origin.source_bit_offset = 91;
    origin.word_swapped = true;
    origin.oamd_config.sample_offset = offset;
    origin.oamd_config.group_id = 3;
    return origin;
}

JocDecodedFrame parameters(std::size_t count, unsigned sequence, bool swap_rows = false) {
    JocDecodedFrame p;
    p.channels = 5;
    p.sequence_count = sequence;
    p.clip_gain_x = 4;
    p.clip_gain = 1;
    p.objects.resize(count);
    for (std::size_t r = 0; r < count; ++r) {
        auto& row = p.objects[r];
        row.side_info_present = true;
        row.band_count = row.data_points = 1;
        row.quantization_steps = 96;
        row.coefficients.assign(5, 48);
        row.coefficients[(swap_rows ? 1 - r : r) % 5] = 53;
    }
    return p;
}

std::shared_ptr<const SceneFrame> base(std::int64_t start, bool lfe = false) {
    SceneFrameData data;
    data.info = source(start).owner;
    std::vector<Role> roles{Role::front_left, Role::front_right, Role::centre,
                            Role::surround_left, Role::surround_right};
    if (lfe) roles.push_back(Role::lfe);
    DirectSpeakers bed;
    for (unsigned c = 0; c < roles.size(); ++c) {
        SignalId id{49 - 3 * c};
        std::vector<float> samples(1536);
        if (roles[c] == Role::lfe) {
            for (int n = 0; n < 1536; ++n)
                samples[n] = static_cast<float>(.25 * std::sin(2 * std::numbers::pi * 55 * n / 48000));
        } else {
            samples[41 + c * 73] = static_cast<float>(.25 - .075 * c);
        }
        data.planes.push_back({id, std::move(samples)});
        bed.signals.push_back(id);
        bed.layout.push_back({roles[c], {}, 0});
    }
    std::ranges::reverse(data.planes);
    data.elements.push_back({ElementId{28}, std::move(bed)});
    auto result = SceneFrame::create(data);
    CHECK(result);
    return result.frame;
}

JocSignalBlock signal(std::int64_t start = 0, std::size_t rows = 2, bool lfe = false) {
    JocSignalDecoder decoder(prot64);
    CHECK(decoder.submit(parameters(rows, 0), *base(start, lfe)) == JocSignalStatus::ok);
    auto result = decoder.receive(1536);
    CHECK(result.status == JocSignalStatus::ok);
    return result.block;
}

void identity_and_sources() {
    auto observed = [](bool swap_rows, bool swap_metadata) {
        JocSignalDecoder signals(prot64);
        JocSceneBinding binding;
        std::array<std::array<float, 2>, 2> impulses{};
        for (int n = 0; n < 2; ++n) {
            const int start = n * 1536;
            CHECK(signals.submit(parameters(2, n, swap_rows), *base(start)) == JocSignalStatus::ok);
            CHECK(binding.submit(source(start), metadata(swap_metadata ? swapped : normal)) == S::ok);
            auto bound = binding.bind(signals.receive(1536).block);
            CHECK(bound.status == S::ok);
            if (!n) continue;
            const auto& f = *bound.frame;
            const auto& slots = f.audio_owner->slots;
            CHECK(slots.size() == 2 && f.updates.size() == 1 && f.current && !f.previous);
            for (unsigned i = 0; i < 2; ++i) {
                const auto& mapping = slots[i];
                const auto& state = f.updates[0].native().objects[i];
                CHECK(std::get<OamdDynamicSlot>(mapping.slot).ordinal == i);
                CHECK(std::get<JocRow>(mapping.source).index == i);
                const auto pcm = f.samples(mapping.signal);
                CHECK(pcm.data() == f.audio.row(i).data());
                const bool left = state.position.value->coarse[0] == 8;
                CHECK(state.gain_db.value == (left ? 1 : -6));
                impulses[left ? 0 : 1] = {pcm[577 + 41], pcm[577 + 114]};
            }
        }
        return impulses;
    };
    const auto a = observed(false, false), b = observed(true, false);
    const auto c = observed(false, true), d = observed(true, true);
    const auto coeff = 5 * 820.0 / 4096;
    CHECK(std::abs(a[0][0] - .25 * coeff) < 1e-6 && std::abs(a[0][1]) < .0001);
    CHECK(std::abs(a[1][1] - .175 * coeff) < 1e-6 && std::abs(a[1][0]) < .0001);
    CHECK(b[0] == a[1] && b[1] == a[0] && b == c && a == d);

    const auto typed = signal(0, 9, true);
    JocSceneBinding binding;
    CHECK(binding.submit(source(0), metadata(mixed)) == S::ok);
    auto bound = binding.bind(typed);
    CHECK(bound.status == S::ok);
    const auto& f = *bound.frame;
    const auto& slots = f.audio_owner->slots;
    CHECK(slots.size() == 10 && slots[0].slot == OamdSlot(OamdBedSlot{0, OamdSpeaker::left}));
    CHECK(slots[3].slot == OamdSlot(OamdBedSlot{1, OamdSpeaker::left}));
    CHECK(slots[8].slot == OamdSlot(OamdIsfSlot{0, OamdRing::upper, 1}));
    CHECK(slots[9].slot == OamdSlot(OamdDynamicSlot{0}));
    std::set<ElementId> elements;
    std::set<SignalId> ids;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        CHECK(elements.insert(slots[i].element).second && ids.insert(slots[i].signal).second);
        const auto plane = f.samples(slots[i].signal);
        if (i == 2) {
            CHECK(std::holds_alternative<BaseLfe>(slots[i].source));
            for (int n = 0; n < 1536; ++n) {
                float expected = n < 577 ? 0 : static_cast<float>(
                    .25 * std::sin(2 * std::numbers::pi * 55 * (n - 577) / 48000));
                CHECK(plane[n] == expected);
            }
        } else {
            const auto r = i - (i > 2);
            CHECK(std::get<JocRow>(slots[i].source).index == r && plane.data() == typed.row(r).data());
        }
    }
    CHECK(f.samples(SignalId{999}).empty());
    binding.reset();
    CHECK(binding.submit(source(0), metadata(with_lfe)) == S::ok);
    bound = binding.bind(signal(0, 2, true));
    CHECK(bound.status == S::ok && std::holds_alternative<BaseLfe>(bound.frame->audio_owner->slots[0].source));
}

// An independent per-sample oracle compares the original signalled endpoints,
// activity and payload applicability. Chunks include random cuts and exact event edges.
void timeline(int cuts) {
    const std::int64_t F = 8192;
    const std::array<std::int64_t, 5> events{9906, 10066, 10130, 10240, 12864};
    const std::array<int, 5> lengths{512, 2048, 0, 512, 32};
    const std::array<std::int64_t, 3> anchors{9792, 10240, 11264};
    const std::array<std::int64_t, 3> coverage_ends{10301, 10512, 12800};
    const std::array<std::string_view, 3> frames{pulse, zero_start, tail_event};
    JocSceneBinding binding;
    JocSignalDecoder signals(prot64);
    std::mt19937 rng(47);
    std::int64_t next = F - 577;
    int owner{};
    std::array<std::pair<ElementId, SignalId>, 2> identities;
    std::shared_ptr<const JocBoundFrame> held;
    auto consume = [&](unsigned count) {
        unsigned consumed{};
        while (consumed < count) {
            unsigned size = cuts == 0 ? count : 1 + rng() % 271;
            if (cuts == 2) {
                for (auto event : events)
                    if (event > next) { size = std::min<unsigned>(size, static_cast<unsigned>(event - next)); break; }
            }
            auto raw = signals.receive(size);
            CHECK(raw.status == JocSignalStatus::ok);
            auto r = binding.bind(raw.block);
            CHECK(r.status == S::ok);
            const auto& f = *r.frame;
            CHECK(f.audio.info().start_sample == next && f.audio.info().filter_tail == (owner == 3));
            CHECK(f.audio_owner->origin.owner.start_sample == F + std::min(owner, 2) * 1536);
            CHECK(f.audio_owner->slots.size() == identities.size());
            for (std::size_t i = 0; i < identities.size(); ++i) {
                const auto& slot = f.audio_owner->slots[i];
                if (next == F - 577) identities[i] = {slot.element, slot.signal};
                CHECK((identities[i] == std::pair{slot.element, slot.signal}));
                CHECK(f.samples(slot.signal).data() == raw.block.row(i).data());
            }
            auto prev = f.previous, current = f.current;
            std::size_t activation{};
            for (unsigned n = 0; n < f.audio.info().sample_count; ++n, ++next) {
                if (activation < f.updates.size() && f.updates[activation].start_sample == next) {
                    prev = current;
                    current = f.updates[activation++];
                }
                auto index = std::upper_bound(events.begin(), events.end(), next) - events.begin();
                CHECK(bool(current) == (index >= 1) && bool(prev) == (index >= 2));
                if (index >= 2) CHECK(prev->start_sample == events[index - 2]);
                if (index >= 1) {
                    auto i = static_cast<std::size_t>(index - 1);
                    CHECK(current->start_sample == events[i] && current->end_sample == events[i] + lengths[i]);
                    CHECK(current->native().objects[0].active == (i != 1));
                    CHECK(current->native().objects[1].active);
                }
                std::vector<std::int64_t> expected, covered;
                for (std::size_t j = 0; j < anchors.size(); ++j)
                    if (anchors[j] <= next && next < coverage_ends[j]) expected.push_back(anchors[j]);
                for (const auto& payload : f.payloads)
                    if (payload->applies_at <= next && next < *payload->coverage_end)
                        covered.push_back(payload->applies_at);
                CHECK(covered == expected);
            }
            CHECK(activation == f.updates.size());
            if (!held && !f.updates.empty() && f.updates.front().start_sample == events.front())
                held = r.frame;
            consumed += f.audio.info().sample_count;
        }
    };
    for (; owner < 3; ++owner) {
        const auto start = F + owner * 1536;
        auto from = source(start, static_cast<std::uint16_t>(anchors[owner] - start));
        if (owner < 2) from.oamd_config.duration = coverage_ends[owner] - anchors[owner];
        auto md = metadata(frames[owner]);
        CHECK(binding.submit(from, md) == S::ok);
        md.payload.clear();
        md.elements.clear();
        from.oamd_config.sample_offset.reset();
        CHECK(binding.submit(source(start + 1536), metadata()) == S::need_audio);
        CHECK(signals.submit(parameters(2, owner), *base(start)) == JocSignalStatus::ok);
        consume(1536);
    }
    binding.finish();
    binding.finish();
    signals.finish();
    consume(1152);
    CHECK(next == F + 3 * 1536 - 577 + 1152);
    CHECK(binding.bind({}).status == S::end_of_stream && binding.bind({}).status == S::end_of_stream);
    CHECK(binding.submit(source(next), metadata()) == S::input_closed);
    binding.reset();
    CHECK(binding.bind({}).status == S::need_metadata && held);
    auto saved = held->updates.front();
    auto& native = saved.source->native;
    CHECK(native.payload == metadata(pulse).payload && native.issues.size() == 1);
    CHECK(native.issues[0].issue == OamdIssue::unknown_element);
    CHECK(saved.source->origin.oamd_config.sample_offset == 1600 && saved.source->origin.word_swapped);
    CHECK(saved.source->origin.source_bit_offset == 91 && saved.source->origin.access_unit == 4321);
    auto bits = *BitReader::from_range(native.range(native.elements[1].body));
    std::uint64_t raw{};
    CHECK(bits.read(7, raw) && raw == 0x5b);
}

void rejected_transactions() {
    const auto good = signal(), lfe = signal(0, 2, true);
    JocSceneBinding b;
    CHECK(b.submit(source(0), metadata(duplicates)) == S::conflicting_time);
    // The mixed programme's second bed uses a two-label nonstandard mask.
    CHECK(b.submit(source(0), metadata("127c20280003000884800051d25242c8e9292164749490b23b78b00800"))
          == S::unresolved_program);
    // The second bed requests another LFE or a separate LFE2.
    CHECK(b.submit(source(0), metadata("107c202a02000442200028e9292164749490b23a4a485ca2c02000"))
          == S::unsupported_lfe_assignment);
    CHECK(b.submit(source(0), metadata("107c202b00000442200028e9292164749490b23a4a485ca2c02000"))
          == S::unsupported_lfe_assignment);
    auto from = source(0);
    from.oamd_config.duration = std::numeric_limits<std::uint64_t>::max();
    CHECK(b.submit(from, metadata()) == S::invalid_interval);
    from.oamd_config.duration = 1536;
    CHECK(b.submit(from, metadata()) == S::ok);
    CHECK(b.bind(signal(0, 1)).status == S::incompatible_rows);
    CHECK(b.bind(signal(0, 3)).status == S::incompatible_rows);
    CHECK(b.bind(lfe).status == S::unexpected_lfe);
    CHECK(b.bind(signal(8)).status == S::incompatible_audio);
    CHECK(b.bind(good).status == S::ok && b.bind(good).status == S::need_metadata);
    CHECK(b.submit(source(1536), metadata(with_lfe)) == S::topology_change);
    CHECK(b.submit(source(1537), metadata()) == S::discontinuity);
    from = source(1536);
    from.owner.epoch++;
    CHECK(b.submit(from, metadata()) == S::discontinuity);
    CHECK(b.submit(source(1536), metadata()) == S::ok);
    CHECK(b.bind(signal(1536)).status == S::discontinuity);
    b.reset();
    CHECK(b.submit(source(0), metadata(with_lfe)) == S::ok);
    CHECK(b.bind(good).status == S::missing_lfe && b.bind(lfe).status == S::ok);
    b.reset();
    CHECK(b.submit(source(0, 1536), metadata()) == S::ok);
    CHECK(b.bind(good).status == S::ok);
    CHECK(b.submit(source(1536), metadata()) == S::conflicting_time); // same payload anchor and update
    CHECK(b.submit(source(1536, 1), metadata()) == S::ok);
    b.reset();
    CHECK(b.submit(source(0), metadata(maximum)) == S::ok);
    CHECK(b.bind(good).status == S::ok);
    CHECK(b.submit(source(1536, 511), metadata()) == S::conflicting_time); // same update at 2047
    CHECK(b.submit(source(1536), metadata()) == S::ok); // complete update precedes the pending one
    JocSignalDecoder ordered(prot64);
    CHECK(ordered.submit(parameters(2, 0), *base(0)) == JocSignalStatus::ok);
    CHECK(ordered.receive(1536).status == JocSignalStatus::ok);
    CHECK(ordered.submit(parameters(2, 1), *base(1536)) == JocSignalStatus::ok);
    auto reordered = b.bind(ordered.receive(1536).block).frame;
    CHECK(reordered && reordered->updates.size() == 2);
    CHECK(reordered->updates[0].start_sample == 1536 && reordered->updates[1].start_sample == 2047);
    b.reset();
    // The update at 2016 fully reuses the signalled sample-zero properties.
    CHECK(b.submit(source(0), metadata("0304740807e51d2058040a25290b008140")) == S::ok);
    CHECK(b.bind(good).status == S::ok);
    CHECK(b.submit(source(1536), metadata(swapped)) == S::dependent_update_order);
    CHECK(b.submit(source(1536), metadata()) == S::ok); // inserted predecessor has the same properties
    b.reset();
    CHECK(b.submit(source(0), metadata(maximum)) == S::ok);
    CHECK(b.bind(good).status == S::ok);
    // A pending update at 2047 falls between this new owner's 1536 and
    // 2304 updates; the latter reuses properties decoded from its first.
    CHECK(b.submit(source(1536), metadata("030474080305294858040a23a40b008140")) == S::dependent_update_order);
    CHECK(b.submit(source(1536), metadata("0304740803051d2058040a25290b008140")) == S::ok);
    b.reset();
    CHECK(b.submit(source(0), metadata("0304740807e51d2058040a25290b008140")) == S::ok);
    CHECK(b.bind(good).status == S::ok);
    // Two complete intervening updates. Only the last one (at 1568) is the
    // predecessor for reuse at 2016, even though the first (at 1536) differs.
    CHECK(b.submit(source(1536), metadata("030442c04001294a42c02031d440b00811d2058040652921601000"))
          == S::ok);

    const auto hi = std::numeric_limits<std::int64_t>::max();
    const auto lo = std::numeric_limits<std::int64_t>::min();
    b.reset();
    CHECK(b.submit(source(lo + 576), metadata()) == S::invalid_interval);
    CHECK(b.submit(source(hi - 2110), metadata()) == S::invalid_interval);
    from = source(hi - 3000, 512);
    from.oamd_config.duration = 3000;
    CHECK(b.submit(from, metadata()) == S::invalid_interval); // explicit coverage endpoint
    CHECK(b.submit(source(hi - 4100, 2047), metadata(maximum)) == S::invalid_interval); // ramp end
    CHECK(b.submit(source(hi - 3000, 2047), metadata(maximum)) == S::invalid_interval); // event start
    CHECK(b.submit(source(lo + 577), metadata()) == S::ok);
    CHECK(b.bind(signal(lo + 577)).status == S::ok);
}

void coverage_without_endpoint() {
    JocSceneBinding binding;
    JocSignalDecoder signals(prot64);
    auto accept = [&](int sequence, unsigned offset) {
        auto t = sequence * 1536;
        CHECK(binding.submit(source(t, offset), metadata()) == S::ok);
        CHECK(signals.submit(parameters(2, sequence), *base(t)) == JocSignalStatus::ok);
    };
    auto read = [&](unsigned count) {
        auto result = binding.bind(signals.receive(count).block);
        CHECK(result.status == S::ok);
        return result.frame;
    };
    accept(0, 1600);
    CHECK(read(1536)->payloads.empty());
    accept(1, 0);
    auto onsets = read(1536);
    CHECK(!onsets->prior_unknown_coverage && onsets->payloads.size() == 2);
    accept(2, 1000);
    auto overlap = read(577);
    CHECK(overlap->payloads.size() == 1 && overlap->payloads[0]->coverage_end == 3072);
    auto gap = read(400);
    CHECK(gap->audio.info().start_sample == 3072 && gap->payloads.empty());
    CHECK(gap->prior_unknown_coverage && gap->prior_unknown_coverage->applies_at == 1600);
    CHECK(!gap->prior_unknown_coverage->coverage_end);
    binding.reset();
    signals.reset();
    accept(0, 0);
    CHECK(!read(1536)->prior_unknown_coverage);
}

void owners_without_updates() {
    constexpr auto trim = "01048000", full = "01045400045f7e0100", orphan = "010544f840";
    JocSceneBinding binding;
    JocSignalDecoder signals(prot64);
    OamdDecoder decoder;
    auto owner = [&](unsigned sequence, std::string_view hex) {
        auto start = static_cast<std::int64_t>(sequence) * 1536;
        CHECK(binding.submit(source(start), metadata(decoder, hex)) == S::ok);
        CHECK(signals.submit(parameters(1, sequence), *base(start)) == JocSignalStatus::ok);
        auto result = binding.bind(signals.receive(1536).block);
        CHECK(result.status == S::ok);
        return result.frame;
    };
    const auto first = owner(0, trim);
    CHECK(!first->current && !first->previous && first->updates.empty());
    CHECK(std::get<OamdTrim>(first->payloads[0]->native.elements[0].data).mode == OamdTrimMode::defaults);
    const auto active = owner(1, full);
    CHECK(active->updates.size() == 1 && active->updates.front().start_sample == 1536);
    const auto later = owner(2, trim);
    CHECK(later->current && later->current->source == active->audio_owner && later->updates.empty());
    CHECK(later->current->native().objects[0].active && later->current->start_sample == 1536);
    CHECK(std::get<OamdTrim>(later->audio_owner->native.elements[0].data).mode == OamdTrimMode::defaults);
    const auto unknown = owner(3, orphan);
    const auto& native = unknown->audio_owner->native;
    CHECK(unknown->current->source == active->audio_owner && unknown->updates.empty());
    CHECK(native.issues.size() == 1 && native.issues[0].issue == OamdIssue::missing_object_element);
    CHECK(std::holds_alternative<std::monostate>(native.elements[0].data));
    CHECK(native.payload == metadata(orphan).payload);
    const auto reused = owner(4, "01085400045f7e0100a068");
    const auto& state = reused->updates.front().native().objects[0];
    CHECK(state.divergence_reused && state.divergence.origin == OamdOrigin::unresolved_extension);
    CHECK(!state.divergence.value);
}

void multiple_object_elements() {
    constexpr auto ordered = "01085400045f7e01002a00122fbf0080";
    constexpr auto reversed = "01085400245f7e01002a00022fbf0080";
    for (std::string_view hex : {ordered, reversed}) {
        JocSceneBinding b;
        JocSignalDecoder audio(prot64);
        OamdDecoder decoder;
        CHECK(b.submit(source(0), metadata(decoder, hex)) == S::ok);
        CHECK(audio.submit(parameters(1, 0), *base(0)) == JocSignalStatus::ok);
        auto first = b.bind(audio.receive(577 + 32).block).frame;
        auto second = b.bind(audio.receive(1).block).frame;
        CHECK(first && second && first->updates.size() == 1 && second->updates.size() == 1);
        const auto& a = first->updates[0];
        const auto& c = second->updates[0];
        CHECK(a.start_sample == 0 && a.element_index == (hex == reversed) && a.update_index == 0);
        CHECK(c.start_sample == 32 && c.element_index == (hex == ordered) && c.update_index == 0);
        CHECK(second->current && second->current->start_sample == 0 && !second->previous);
        CHECK(c.native().objects[0].active && !second->samples(second->audio_owner->slots[0].signal).empty());
        CHECK(b.bind(audio.receive(1536).block).status == S::ok);
        auto next = metadata(decoder, "01085400045f7e0100a068"); // mode 1, both element endpoints were zero
        CHECK(b.submit(source(1536), next) == S::ok);
        CHECK(audio.submit(parameters(1, 1), *base(1536)) == JocSignalStatus::ok);
        auto continued = b.bind(audio.receive(1536).block).frame;
        CHECK(continued && continued->updates.size() == 1 && continued->updates[0].start_sample == 1536);
        const auto& slot = continued->updates[0].native().objects[0];
        CHECK(slot.divergence_reused && slot.divergence.origin == OamdOrigin::previous_update);
        CHECK(slot.divergence.value == 0 && continued->current->start_sample == 32);
    }
    JocSceneBinding b;
    CHECK(b.submit(source(0), metadata("01085400045f7e010024000300")) == S::conflicting_time);
    CHECK(b.submit(source(0), metadata("0108541800204066a82e1040506070835500")) == S::too_many_updates);
    CHECK(b.submit(source(0), metadata("0108541800204066a82a0c4050607354")) == S::ok);
    auto eight = b.bind(signal(0, 1)).frame;
    CHECK(eight && eight->updates.size() == 8);
    for (unsigned i = 0; i < 8; ++i) {
        auto& event = eight->updates[i];
        CHECK(event.start_sample == i * 32 && event.element_index == i / 4 && event.update_index == i % 4);
    }
    b.reset();
    CHECK(b.submit(source(0), metadata("010c5400045f7e01002a00122fbf0080503300")) == S::ok);
    auto ambiguous = b.bind(signal(0, 1)).frame;
    CHECK(ambiguous && ambiguous->updates.size() == 2);
    CHECK(ambiguous->audio_owner->native.issues.front().issue == OamdIssue::ambiguous_object_element);
    for (const auto& e : ambiguous->updates)
        CHECK(e.native().objects[0].divergence.origin == OamdOrigin::unresolved_extension);
}

void divergence_reuse_order() {
    constexpr auto reserved = "01085400045f7e0100a27c20", orphan = "010544f840";
    constexpr auto reuse = "01085400045f7e0100a068", explicit_one = "01085400045f7e0100a066";
    for (std::string_view initial : {reserved, orphan, explicit_one}) {
        for (std::string_view delayed : {reserved, reuse}) {
            OamdDecoder decoder;
            JocSceneBinding b;
            JocSignalDecoder signals(prot64);
            auto audio = [&](unsigned n) {
                CHECK(signals.submit(parameters(1, n), *base(n * 1536)) == JocSignalStatus::ok);
                auto result = b.bind(signals.receive(1536).block);
                CHECK(result.status == S::ok);
                return result.frame;
            };
            CHECK(b.submit(source(0), metadata(decoder, initial)) == S::ok);
            audio(0);
            CHECK(b.submit(source(1536, 2047), metadata(decoder, delayed)) == S::ok);
            audio(1);
            const auto present = metadata(decoder, explicit_one);
            // A directly coded reserved value remains independent. A mode-1
            // reuse of the very same unavailable value depends on its source.
            const bool changes_value = delayed == reuse && initial != explicit_one;
            if (changes_value) {
                CHECK(b.submit(source(3072), present) == S::dependent_update_order);
                CHECK(b.submit(source(3072, 512), present) == S::ok);
            } else {
                CHECK(b.submit(source(3072), present) == S::ok);
            }
            auto r = audio(2);
            CHECK(r->updates.size() == 2);
            const auto& from = r->updates[changes_value ? 0 : 1];
            CHECK(from.start_sample == 3583);
            const auto expected = delayed == reuse && initial == explicit_one ? std::optional{1.0} : std::nullopt;
            CHECK(from.native().objects[0].divergence.value == expected);
            CHECK(from.native().objects[0].divergence_reused == (delayed == reuse));
            CHECK(r->updates[changes_value ? 1 : 0].native().objects[0].divergence.value == 1.0);
        }
    }
}

void divergence_reuse_at_start() {
    constexpr auto reuse = "01085400045f7e0100a068", explicit_one = "01085400045f7e0100a066";
    constexpr struct {
        std::string_view first, second;
        S expected;
    } cases[] = {
        {reuse, reuse, S::ok},
        {explicit_one, reuse, S::dependent_update_order},
        {reuse, explicit_one, S::dependent_update_order},
    };
    for (const auto& test : cases) {
        OamdDecoder decoder;
        JocSceneBinding binding;
        JocSignalDecoder signals(prot64);
        CHECK(binding.submit(source(0, 2047), metadata(decoder, test.first)) == S::ok);
        CHECK(signals.submit(parameters(1, 0), *base(0)) == JocSignalStatus::ok);
        auto first = binding.bind(signals.receive(1536).block);
        CHECK(first.status == S::ok && first.frame->updates.empty());

        CHECK(binding.submit(source(1536), metadata(decoder, test.second)) == test.expected);
        if (test.expected == S::dependent_update_order) continue;

        CHECK(signals.submit(parameters(1, 1), *base(1536)) == JocSignalStatus::ok);
        auto result = binding.bind(signals.receive(1536).block);
        CHECK(result.status == S::ok);
        const auto& frame = *result.frame;
        CHECK(frame.samples(frame.audio_owner->slots[0].signal).size() == 1536);
        CHECK(!frame.current && frame.updates.size() == 2);
        CHECK(frame.updates[0].start_sample == 1536 && frame.updates[1].start_sample == 2047);
        for (const auto& event : frame.updates) {
            const auto& object = event.native().objects[0];
            CHECK(object.divergence_reused && !object.divergence.value);
            CHECK(object.divergence.origin == OamdOrigin::missing_predecessor);
            const auto& issues = event.source->native.issues;
            CHECK(issues.size() == 1 && issues[0].issue == OamdIssue::missing_predecessor);
        }
    }
}

void differential_predecessor() {
    // At 2016 the second update supplies gain=0, reuses priority, and sends
    // a differential X of +1 from (10,5,0). Intervene with a change in gain,
    // then independently distinguish a changed coordinate base and priority.
    JocSceneBinding b;
    JocSignalDecoder signals(prot64);
    CHECK(b.submit(source(0), metadata("01046c0807e5292858040d19002000")) == S::ok);
    CHECK(signals.submit(parameters(1, 0), *base(0)) == JocSignalStatus::ok);
    CHECK(b.bind(signals.receive(1536).block).status == S::ok);
    CHECK(b.submit(source(1536), metadata("01045800050b24580400")) == S::dependent_update_order);
    CHECK(b.submit(source(1536), metadata("01045c00050a5142c02000")) == S::dependent_update_order);
    CHECK(b.submit(source(1536), metadata("01045800050b28580400")) == S::ok);
    CHECK(signals.submit(parameters(1, 1), *base(1536)) == JocSignalStatus::ok);
    auto result = b.bind(signals.receive(1536).block).frame;
    CHECK(result && result->updates.size() == 2);
    const auto& before = result->updates[0].native().objects.front();
    const auto& after = result->updates[1].native().objects.front();
    CHECK(before.gain_db.value == 10 && after.gain_db.value == 0);
    CHECK(after.priority.origin == OamdOrigin::previous_update && after.priority.value == 1);
    CHECK(after.position.value->differential && after.position.value->coarse[0] == 11);
}

void zero_duration_onset() {
    JocSceneBinding binding;
    JocSignalDecoder signals(prot64);
    auto from = source(0);
    from.oamd_config.duration = 0;
    CHECK(binding.submit(from, metadata(zero_start)) == S::ok);
    CHECK(signals.submit(parameters(2, 0), *base(0)) == JocSignalStatus::ok);
    auto pre = binding.bind(signals.receive(577).block).frame;
    auto onset = binding.bind(signals.receive(1).block).frame;
    auto next = binding.bind(signals.receive(100).block).frame;
    CHECK(pre && pre->payloads.empty() && pre->updates.empty());
    CHECK(onset && onset->payloads.size() == 1 && onset->payloads[0]->coverage_end == 0);
    CHECK(onset->updates.size() == 1 && onset->updates[0].end_sample == 512);
    CHECK(next && next->payloads.empty() && next->current && next->current->end_sample == 512);
}

void finite_horizon_and_ownership() {
    JocSceneBinding binding;
    JocSignalDecoder signals(prot64);
    std::shared_ptr<const JocBoundFrame> saved;
    for (int i = 0; i < 24; ++i) {
        auto start = i * 1536;
        auto md = metadata(maximum);
        auto* alias = md.payload.data();
        CHECK(binding.submit(source(start, 2047), std::move(md)) == S::ok);
        alias[0] ^= 0xf0; // Caller can retain mutable aliases even across std::move.
        CHECK(signals.submit(parameters(2, i), *base(start)) == JocSignalStatus::ok);
        auto r = binding.bind(signals.receive(1536).block);
        CHECK(r.status == S::ok);
        if (i == 2) {
            CHECK(r.frame->payloads.size() == 1 && r.frame->payloads[0]->applies_at == 3583);
            CHECK(!r.frame->payloads[0]->coverage_end); // Later-than-owner onset, no transmitted end.
        }
        if (i < 3) CHECK(r.frame->updates.empty());
        else {
            CHECK(r.frame->updates.size() == 1);
            auto& u = r.frame->updates[0];
            CHECK(u.start_sample == (i - 3) * 1536 + 4094 && u.end_sample == u.start_sample + 2048);
            CHECK(u.native().objects.size() == 2 && u.source->native.payload[0] == 3);
        }
        if (i == 4) saved = r.frame;
    }
    signals.reset();
    binding.reset();
    CHECK(saved && saved->audio_owner->native.payload[0] == 3 && saved->current && !saved->previous);
    CHECK(saved->updates.front().native().objects[0].gain_db.value == 1);
    CHECK(saved->samples(saved->audio_owner->slots[0].signal).size() == 1536);
    binding.finish();
    CHECK(binding.bind({}).status == S::end_of_stream);
    binding.reset();
    CHECK(binding.submit(source(0), metadata(zero_start)) == S::ok);
    CHECK(signals.submit(parameters(2, 0), *base(0)) == JocSignalStatus::ok);
    auto preroll = binding.bind(signals.receive(577).block).frame;
    CHECK(preroll && preroll->audio.info().start_sample == -577 && preroll->audio.info().sample_count == 577);
    CHECK(preroll->payloads.empty() && !preroll->current && !preroll->previous && preroll->updates.empty());
    auto first = binding.bind(signals.receive(1).block).frame;
    CHECK(first && first->audio.info().start_sample == 0 && !first->current && !first->previous);
    CHECK(first->updates.size() == 1 && first->updates[0].end_sample == 512);
    auto during = binding.bind(signals.receive(23).block).frame;
    CHECK(during && during->current && !during->previous && during->updates.empty());
    auto orphan = [] {
        JocSceneBinding local;
        CHECK(local.submit(source(0), metadata()) == S::ok);
        return local.bind(signal()).frame;
    }();
    CHECK(orphan && orphan->updates[0].native().objects[0].gain_db.value == 1);
    auto id = orphan->audio_owner->slots[0].signal;
    CHECK(std::abs(orphan->samples(id)[577 + 41]) > .01f);
}

} // namespace

int main() {
    try {
        identity_and_sources();
        for (int cuts = 0; cuts < 3; ++cuts) timeline(cuts);
        rejected_transactions();
        owners_without_updates();
        multiple_object_elements();
        divergence_reuse_order();
        divergence_reuse_at_start();
        differential_predecessor();
        coverage_without_endpoint();
        zero_duration_onset();
        finite_horizon_and_ownership();
        std::cout << "Native signal identity, 3 sample-by-sample timelines, source ownership and transaction checks passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
