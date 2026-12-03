// SPDX-License-Identifier: Apache-2.0
#include <ooa/oamd.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <string_view>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
#define CHECK(x)                                                                                           \
    do {                                                                                                   \
        if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + " " #x);                             \
    } while (false)

struct Bits {
    std::vector<std::uint8_t> bytes;
    std::size_t count{};
    void put(unsigned value, unsigned width) {
        for (unsigned i = width; i; --i) {
            if (count % 8 == 0) bytes.push_back(0);
            bytes.back() |= ((value >> (i - 1)) & 1U) << (7 - count++ % 8);
        }
    }
    void append(const Bits& other) {
        for (std::size_t i = 0; i < other.count; ++i) put((other.bytes[i / 8] >> (7 - i % 8)) & 1U, 1);
    }
    void pad() { put(0, (8 - count % 8) % 8); }
    BitRange range() const { return {bytes, 0, count}; }
};
struct Element {
    unsigned id;
    Bits bits;
    unsigned alternate{};
    bool discard{};
};

void count(Bits& b, unsigned value, unsigned width, unsigned extra) {
    const unsigned limit = (1U << width) - 1;
    b.put(std::min(value, limit), width);
    if (value >= limit) b.put(value - limit, extra);
}
void element_length(Bits& b, unsigned value) {
    std::vector<unsigned> digits{value % 16};
    while (value >= 16) {
        value = value / 16 - 1;
        digits.push_back(value % 16);
    }
    for (auto i = digits.size(); i > 0; --i) {
        b.put(digits[i - 1], 4);
        b.put(i > 1, 1);
    }
}
Bits packet(unsigned slots, const Bits& program, const std::vector<Element>& elements,
            bool alternates = false) {
    Bits b;
    b.put(0, 2);
    count(b, slots - 1, 5, 7);
    b.append(program);
    b.put(alternates, 1);
    count(b, static_cast<unsigned>(elements.size()), 4, 5);
    for (const auto& el : elements) {
        Bits content;
        if (alternates) content.put(el.alternate, 4);
        content.put(el.discard, 1);
        content.append(el.bits);
        content.pad();
        b.put(el.id, 4);
        element_length(b, static_cast<unsigned>(content.count / 8 - 1));
        b.append(content);
    }
    b.pad();
    return b;
}
Bits dynamic(bool lfe = false) {
    Bits p;
    p.put(1, 1);
    p.put(lfe, 1);
    return p;
}
OamdFrame decode(OamdDecoder& d, const Bits& b) {
    auto r = d.decode(b.range());
    CHECK(r.error == OamdError::none);
    CHECK(r.consumed_bits == b.count);
    return std::move(r.frame);
}
void layout() {
    OamdDecoder d;
    auto f = decode(d, packet(4, dynamic(true), {}));
    CHECK(f.program.dynamic_only && f.program.lfe_present && f.program.dynamic_count == 3);
    CHECK(std::get<OamdBedSlot>(f.program.slots[0]).speaker == OamdSpeaker::lfe);
    CHECK(std::get<OamdDynamicSlot>(f.program.slots[3]).ordinal == 2);
    f = decode(d, packet(32, dynamic(), {}));
    CHECK(f.program.slots.size() == 32 && std::get<OamdDynamicSlot>(f.program.slots[0]).ordinal == 0);
}

bool near(double a, double b) {
    return std::abs(a - b) < 1e-12;
}
bool has(const OamdFrame& f, OamdIssue issue) {
    return std::ranges::any_of(f.issues, [=](auto d) { return d.issue == issue; });
}
void program_categories() {
    Bits p;
    p.put(0, 1);
    p.put(7, 4); // left-to-right reserved, dynamic, ISF, bed
    p.put(1, 1);
    p.put(1, 1);
    p.put(0, 3); // two bed instances
    p.put(0, 1);
    p.put(1, 1);
    p.put(1 | 4 | 512, 10); // L/R, LFE, LFE2
    p.put(0, 1);
    p.put(0, 1);
    p.put(1 | 8 | (1 << 16), 17); // L, LFE, LFE2
    p.put(4, 3);
    p.put(1, 5); // SR7.5.3.0, two dynamic objects
    OamdDecoder d;
    auto f = decode(d, packet(24, p, {}));
    CHECK(f.issues.size() == 1 && has(f, OamdIssue::unverified_nonstandard_order));
    CHECK(f.program.beds.size() == 2 && f.program.beds[0].mask == 517);
    CHECK(f.program.distribute_bed_channels && f.program.isf_format == 4);
    const OamdSpeaker expected[]{OamdSpeaker::left, OamdSpeaker::right, OamdSpeaker::lfe, OamdSpeaker::lfe2,
                                 OamdSpeaker::left, OamdSpeaker::lfe,   OamdSpeaker::lfe2};
    for (unsigned n = 0; n < 7; ++n) {
        auto bed = std::get<OamdBedSlot>(f.program.slots.at(n));
        CHECK(bed.speaker == expected[n] && bed.instance == (n >= 4));
    }
    CHECK(std::get<OamdIsfSlot>(f.program.slots.at(7)).number == 1);
    CHECK(std::get<OamdIsfSlot>(f.program.slots.at(14)).ring == OamdRing::upper);
    CHECK(std::get<OamdIsfSlot>(f.program.slots.at(21)).number == 3);
    CHECK(std::get<OamdDynamicSlot>(f.program.slots.at(22)).ordinal == 0);
    Bits surround;
    surround.put(0, 1);
    surround.put(1, 4);
    surround.put(0, 1);
    surround.put(0, 1);
    surround.put(0, 1);
    surround.put(1, 1);
    surround.put(0b0010111111, 10);
    auto bed714 = decode(d, packet(12, surround, {}));
    const OamdSpeaker ordered[]{OamdSpeaker::left,           OamdSpeaker::right,
                                OamdSpeaker::centre,         OamdSpeaker::lfe,
                                OamdSpeaker::left_surround,  OamdSpeaker::right_surround,
                                OamdSpeaker::left_back,      OamdSpeaker::right_back,
                                OamdSpeaker::top_front_left, OamdSpeaker::top_front_right,
                                OamdSpeaker::top_back_left,  OamdSpeaker::top_back_right};
    for (unsigned n = 0; n < 12; ++n)
        CHECK(std::get<OamdBedSlot>(bed714.program.slots[n]).speaker == ordered[n]);
    auto bad = d.decode(packet(23, p, {}).range());
    CHECK(bad.error == OamdError::inconsistent_program && bad.error_bit == 2);
    constexpr unsigned counts[]{4, 8, 10, 14, 15, 30};
    for (unsigned format = 0; format < 6; ++format) {
        Bits isf;
        isf.put(0, 1);
        isf.put(2, 4);
        isf.put(format, 3);
        f = decode(d, packet(counts[format], isf, {}));
        CHECK(f.program.slots.size() == counts[format]);
        if (format == 5) CHECK(std::get<OamdIsfSlot>(f.program.slots.back()).ring == OamdRing::zenith);
    }
    Bits unknown;
    unknown.put(0, 1);
    unknown.put(10, 4);
    unknown.put(7, 3);
    unknown.put(0, 4);
    unknown.put(0xca, 8); // reserved data contains meaningful opaque bits
    f = decode(d, packet(2, unknown, {}));
    CHECK(has(f, OamdIssue::reserved_isf) && has(f, OamdIssue::reserved_program_category));
    CHECK(f.program.slots.empty() && f.program.reserved_data.bit_count == 8);
    auto raw = *BitReader::from_range(f.range(f.program.reserved_data));
    std::uint64_t v;
    CHECK(raw.read(8, v) && v == 0xca);
    Bits general;
    general.put(0, 1);
    general.put(4, 4);
    count(general, 158, 5, 7);
    CHECK(decode(d, packet(159, general, {})).program.dynamic_count == 159);

    Bits lfe;
    lfe.put(0, 1);
    lfe.put(1, 4);
    lfe.put(0, 1);
    lfe.put(0, 1);
    lfe.put(1, 1);
    CHECK(decode(d, packet(1, lfe, {})).program.beds[0].assignment == OamdBedAssignment::lfe_only);
}

void basic(Bits& b, unsigned gain = 0, unsigned gain_bits = 0, int priority = -1) {
    b.put(gain, 2);
    if (gain == 2) b.put(gain_bits, 6);
    b.put(priority < 0, 1);
    if (priority >= 0) b.put(static_cast<unsigned>(priority), 5);
}
void point(Bits& b, unsigned x = 31, unsigned y = 31, int z = 0) {
    b.put(x, 6);
    b.put(y, 6);
    b.put(z >= 0, 1);
    b.put(unsigned(std::abs(z)), 4);
}
void render(Bits& b, unsigned x = 31, unsigned y = 31, int z = 0) {
    point(b, x, y, z);
    b.put(0, 1); // distance inside room
    b.put(0, 3);
    b.put(1, 1); // no zone constraints, elevation enabled
    b.put(0, 2);
    b.put(0, 1);
    b.put(0, 1); // point, room, snap off
}
void first(Bits& b, bool in_bed = false, unsigned gain = 0, unsigned gain_bits = 0) {
    b.put(0, 1);
    basic(b, gain, gain_bits);
    if (!in_bed) render(b);
    b.put(0, 1);
}
void simple_timing(Bits& b, unsigned blocks = 1) {
    b.put(0, 2);
    b.put(blocks - 1, 3);
    for (unsigned n = 0; n < blocks; ++n) {
        b.put(n, 6);
        b.put(0, 2);
    }
    b.put(1, 1); // reserved data absent
}
const OamdObjects& objs(const OamdFrame& f, std::size_t i = 0) {
    return std::get<OamdObjects>(f.elements.at(i).data);
}
void properties_and_timing() {
    Bits o;
    o.put(1, 2);
    o.put(2, 2);
    o.put(4, 3); // sample offset 18, five updates
    for (unsigned i = 0; i < 5; ++i) {
        o.put(i * 3, 6);
        o.put(std::min(i, 3U), 2);
        if (i == 3) {
            o.put(1, 1);
            o.put(7, 4);
        } // indexed 1001
        if (i == 4) {
            o.put(0, 1);
            o.put(63, 11);
        }
    }
    o.put(0, 1);
    o.put(19, 5);
    // Slot zero.
    o.put(0, 1);
    basic(o, 2, 0, 13);
    point(o, 63, 1, -7);
    o.put(1, 1);
    o.put(0, 1);
    o.put(7, 4); // distance factor 5
    o.put(3, 3);
    o.put(0, 1);
    o.put(2, 2);
    o.put(1, 5);
    o.put(19, 5);
    o.put(31, 5);
    o.put(1, 1);
    o.put(6, 3);
    o.put(3, 2);
    o.put(1, 1);
    o.put(1, 1);
    o.put(1, 4);
    o.put(0xc403, 16); // additional bytes
    o.put(0, 1);
    o.put(2, 2);
    o.put(2, 2);
    o.put(0, 1); // full reuse
    o.put(0, 1);
    o.put(3, 2);
    o.put(1, 2);
    o.put(2, 2);
    o.put(63, 6); // gain only
    o.put(3, 2);
    o.put(1, 4); // position only
    o.put(1, 1);
    o.put(7, 3);
    o.put(4, 3);
    o.put(3, 3); // deltas -1,-4,+3
    o.put(1, 1);
    o.put(1, 1);
    o.put(0, 1);
    o.put(0, 1); // infinity, snap, additional
    o.put(0, 1);
    o.put(0, 2);
    o.put(0, 2);
    o.put(0, 1); // explicit defaults
    o.put(0, 1);
    o.put(3, 2);
    o.put(2, 2);
    o.put(1, 1); // priority only
    o.put(3, 2);
    o.put(8, 4);
    o.put(1, 1);
    o.put(0, 3);
    o.put(0, 2);
    o.put(1, 1);
    o.put(0, 1);
    // Slot one takes gain from slot zero at the same update, even when that
    // slot changes its gain between updates; inactive slots retain their indices.
    first(o, false, 3);
    o.put(1, 1);
    o.put(0, 1);
    o.put(0, 1);
    o.put(1, 2);
    basic(o, 3);
    o.put(1, 2);
    o.put(0, 1);
    render(o);
    o.put(0, 1);
    o.put(0, 1);
    o.put(1, 2);
    basic(o, 1);
    o.put(2, 2);
    o.put(0, 1);
    o.put(0, 1);
    o.put(1, 2);
    basic(o, 0);
    o.put(2, 2);
    o.put(0, 1);

    OamdDecoder d;
    auto f = decode(d, packet(2, dynamic(), {{1, o}}));
    CHECK(f.issues.empty());
    const auto& md = objs(f);
    CHECK(md.reserved == 19 && md.sample_offset == 18 && md.updates.size() == 5);
    const unsigned ramps[]{0, 512, 1536, 1001, 63};
    for (unsigned i = 0; i < 5; ++i) {
        CHECK(md.updates[i].ramp_samples == ramps[i]);
        CHECK(md.updates[i].start_sample == 18 + 96 * i);
    }
    const auto& p = md.updates[0].objects[0];
    CHECK(p.active && p.gain_db.value == 15 && p.priority.value == 13.0 / 32);
    CHECK(p.position.value->distance_factor == 5);
    CHECK(p.position.value->coordinates[0] == 1 && near(p.position.value->coordinates[2], -7.0 / 15));
    CHECK(p.screen.value->screen_factor == 7.0 / 8 && p.screen.value->depth_factor == 2);
    CHECK(p.zones.value->horizontal == OamdHorizontalZone::centre_and_back_only &&
          !p.zones.value->elevation);
    CHECK(near(p.size.value->at(1), 19.0 / 31) && p.size.value->at(2) == 1 && *p.snap.value);
    std::uint64_t data;
    auto extra = *BitReader::from_range(f.range(p.additional_table_data));
    CHECK(extra.read(16, data) && data == 0xc403);
    CHECK(md.updates[0].objects[1].gain_db.origin == OamdOrigin::previous_object);
    CHECK(md.updates[0].objects[1].gain_db.value == 15);
    CHECK(md.updates[1].objects[0].position.origin == OamdOrigin::previous_update);
    const auto& inactive = md.updates[1].objects[1];
    CHECK(!inactive.active && inactive.priority.value == 0 && inactive.gain_db.value == -INFINITY);
    const auto& mixed = md.updates[2].objects[0];
    CHECK(mixed.basic_mask == 1 && mixed.render_mask == 1 && mixed.gain_db.value == -49);
    CHECK(mixed.priority.value == 13.0 / 32 && mixed.priority.origin == OamdOrigin::previous_update);
    CHECK(mixed.position.value->coordinates[0] == 1 && mixed.position.value->coordinates[1] == 0);
    CHECK(near(mixed.position.value->coordinates[2], -4.0 / 15) &&
          mixed.position.value->distance_factor == INFINITY);
    CHECK(*mixed.snap.value == false && md.updates[2].objects[1].gain_db.value == -49);
    const auto& def = md.updates[3].objects[0];
    CHECK(def.active && def.priority.value == 0 && def.position.value->coordinates[0] == .5);
    CHECK(def.zones.value->elevation && !def.screen.value->referenced && !*def.snap.value);
    const auto& screen = md.updates[4].objects[0];
    CHECK(screen.priority.value == 1 && screen.screen.value->screen_factor == .125);
    CHECK(screen.gain_db.value == -INFINITY && *screen.snap.value &&
          screen.position.value->coordinates[1] == .5);
    CHECK(md.updates[3].objects[1].gain_db.value == -INFINITY &&
          md.updates[4].objects[1].gain_db.value == 0);
}

Bits plain_objects(unsigned slots = 1, bool lfe = false) {
    Bits o;
    simple_timing(o);
    for (unsigned i = 0; i < slots; ++i) first(o, lfe && i == 0);
    return o;
}

void extensions() {
    Bits object;
    simple_timing(object, 3);
    // First slot is the LFE bed, including one inactive update.
    first(object, true);
    object.put(1, 1);
    object.put(0, 1);
    object.put(0, 1);
    object.put(2, 2);
    object.put(0, 1);
    object.put(0, 1);
    basic(object, 3);
    render(object, 31, 25, -3);
    object.put(0, 1);
    object.put(0, 1);
    object.put(2, 2);
    object.put(2, 2);
    object.put(0, 1);
    object.put(0, 1);
    object.put(2, 2);
    object.put(3, 2);
    object.put(1, 4);
    object.put(1, 1);
    object.put(1, 3);
    object.put(7, 3);
    object.put(1, 3);
    object.put(0, 1);
    object.put(0, 1);
    object.put(0, 1);
    Bits ext;
    ext.put(1, 1);
    ext.put(1, 1);
    ext.put(0, 2);
    ext.put(1, 2); // .608529
    ext.put(1, 1);
    ext.put(1, 2); // reuse
    ext.put(1, 1);
    ext.put(2, 2);
    ext.put(32, 6); // .704833
    ext.put(1, 1);
    ext.put(1, 1);
    ext.put(5, 3);
    ext.put(3, 2);
    ext.put(0, 2); // X -2, Z +1
    ext.put(0, 1);
    ext.put(1, 1);
    ext.put(2, 3);
    ext.put(1, 2); // Y +2
    OamdDecoder d;
    auto f = decode(d, packet(2, dynamic(true), {{5, ext}, {1, object}}));
    CHECK(f.issues.empty());
    auto& data = std::get<OamdExtension>(f.elements[0].data);
    CHECK(data.object_element_index == 1 && data.divergence_present && data.precision_present);
    CHECK(data.precision[0][1][0] == -2 && data.precision[2][1][1] == 2);
    auto& updates = objs(f, 1).updates;
    CHECK(!updates[0].objects[0].divergence_reused && !updates[0].objects[1].divergence_reused);
    CHECK(updates[1].objects[1].divergence_reused);
    CHECK(updates[0].objects[0].divergence.value == 0 &&
          updates[1].objects[1].divergence.origin == OamdOrigin::previous_update);
    CHECK(updates[0].objects[1].divergence.value == .608529 &&
          updates[2].objects[1].divergence.value == .704833);
    CHECK(near(updates[0].objects[1].position.value->coordinates[0], (31 - .4) / 62.0));
    CHECK(near(updates[0].objects[1].position.value->coordinates[2], (-3 + .2) / 15.0));
    CHECK(updates[1].objects[1].position.value->coordinates[0] == .5);
    CHECK(near(updates[1].objects[1].position.value->coordinates[2], -3.0 / 15));
    CHECK(near(updates[2].objects[1].position.value->coordinates[0], 32.0 / 62));
    CHECK(near(updates[2].objects[1].position.value->coordinates[1], 24.4 / 62));
    CHECK(near(updates[2].objects[1].position.value->coordinates[2], -2.0 / 15));

    Bits reuse;
    reuse.put(1, 1);
    reuse.put(1, 1);
    reuse.put(1, 2);
    reuse.put(0, 1);
    auto next = packet(2, dynamic(true), {{1, plain_objects(2, true)}, {5, reuse}});
    auto bad = d.decode({next.bytes, 0, next.count - 1});
    CHECK(bad.error == OamdError::truncated && bad.consumed_bits == 0);
    auto check_history = [&](double expected) {
        auto frame = decode(d, next);
        auto v = objs(frame).updates[0].objects[1].divergence;
        CHECK(v.origin == OamdOrigin::previous_update && v.value == expected);
    };
    check_history(.704833);
    Bits changed, short_extension;
    changed.put(1, 1);
    changed.put(1, 1);
    changed.put(0, 2);
    changed.put(3, 2);
    changed.put(0, 1);
    short_extension.put(1, 1);
    short_extension.put(1, 1);
    short_extension.put(2, 2);
    auto partial =
        packet(2, dynamic(true), {{1, plain_objects(2, true)}, {5, changed}, {5, short_extension}});
    auto failed = d.decode(partial.range());
    CHECK(failed.error == OamdError::truncated && failed.consumed_bits == 0 &&
          failed.frame.payload.empty());
    check_history(.704833);
    // An alternate-only reserved data set leaves the default data set's history intact.
    auto alternate = decode(d, packet(2, dynamic(true), {{1, {}, 3}, {5, {}, 3}}, true));
    CHECK(has(alternate, OamdIssue::reserved_alternate));
    CHECK(std::holds_alternative<std::monostate>(alternate.elements[0].data));
    check_history(.704833);
    d.reset();
    f = decode(d, next);
    CHECK(has(f, OamdIssue::missing_predecessor) && !objs(f).updates[0].objects[1].divergence.value);
    CHECK(objs(f).updates[0].objects[1].active && objs(f).updates[0].objects[1].position.value);
    decode(d, packet(2, dynamic(true), {{5, ext}, {1, object}}));
    decode(d, packet(1, dynamic(), {}));
    f = decode(d, next);
    CHECK(has(f, OamdIssue::missing_predecessor));

    Bits only_div;
    only_div.put(1, 1);
    only_div.put(1, 1);
    only_div.put(3, 2);
    only_div.put(33, 6);
    only_div.put(0, 1);
    f = decode(d, packet(1, dynamic(), {{1, plain_objects()}, {5, only_div}}));
    CHECK(has(f, OamdIssue::reserved_divergence) && !objs(f).updates[0].objects[0].divergence.value);
    CHECK(objs(f).updates[0].objects[0].divergence.origin == OamdOrigin::reserved);
    f = decode(d, packet(1, dynamic(), {{5, only_div}}));
    CHECK(has(f, OamdIssue::missing_object_element) &&
          std::holds_alternative<std::monostate>(f.elements[0].data));
    f = decode(d, packet(1, dynamic(), {{1, plain_objects()}, {1, plain_objects()}, {5, only_div}}));
    CHECK(has(f, OamdIssue::ambiguous_object_element));
    CHECK(!objs(f).updates[0].objects[0].position.value);
    Bits empty;
    empty.put(0, 2);
    f = decode(d, packet(1, dynamic(), {{5, empty}}));
    CHECK(f.issues.empty() && !std::get<OamdExtension>(f.elements[0].data).object_element_index);
    Bits div;
    div.put(1, 1);
    div.put(1, 1);
    div.put(0, 2);
    div.put(3, 2);
    div.put(0, 1);
    Bits fine;
    fine.put(0, 1);
    fine.put(1, 1);
    fine.put(1, 1);
    fine.put(1, 3);
    fine.put(0, 2);
    f = decode(d, packet(1, dynamic(), {{1, plain_objects()}, {5, div}, {5, fine}}));
    CHECK(f.issues.empty() && objs(f).updates[0].objects[0].divergence.value == 1);
    CHECK(near(objs(f).updates[0].objects[0].position.value->coordinates[0], 31.2 / 62));
    f = decode(d, packet(1, dynamic(), {{5, div}, {1, plain_objects()}, {5, div}, {5, fine}}));
    CHECK(has(f, OamdIssue::ambiguous_extension));
    auto& conflicted = objs(f, 1).updates[0].objects[0];
    CHECK(!conflicted.divergence.value && conflicted.divergence.origin == OamdOrigin::unresolved_extension);
    CHECK(near(conflicted.position.value->coordinates[0], 31.2 / 62));
}

void trim_and_ownership() {
    Bits trim;
    trim.put(1, 2);
    trim.put(3, 2);
    trim.put(2, 2);
    trim.put(0, 1);
    trim.put(0, 1);
    trim.put(31, 5);
    trim.put(2, 4);
    trim.put(15, 4);
    trim.put(7, 4);
    trim.put(0, 1);
    trim.put(3, 4);
    trim.put(1, 1);
    trim.put(15, 4);
    trim.put(0, 1);
    trim.put(1, 1); // cfg1 disabled
    trim.put(0, 1);
    trim.put(0, 1);
    trim.put(1, 5);
    trim.put(0, 4); // cfg2 centre only
    for (int i = 3; i < 9; ++i) trim.put(1, 1);
    trim.put(1, 1);
    trim.put(5, 3); // disable for slots 0,2

    Bits opaque;
    opaque.put(0x52b, 11);
    auto b = packet(3, dynamic(), {{13, opaque, 0, false}, {2, trim}, {14, opaque, 0, true}}, true);
    Bits shifted;
    shifted.put(21, 5);
    shifted.append(b);
    shifted.put(7, 3);
    OamdDecoder d;
    auto r = d.decode({shifted.bytes, 5, b.count});
    CHECK(r.error == OamdError::none && r.consumed_bits == b.count);
    std::ranges::fill(shifted.bytes, 0);
    d.reset();
    const auto& f = r.frame;
    CHECK(f.elements.size() == 3 && f.issues.size() == 2 && has(f, OamdIssue::unknown_element));
    CHECK(f.elements[0].declared_bytes == 2 && !f.elements[0].discard_unknown &&
          f.elements[2].discard_unknown);
    CHECK(f.elements[0].body.bit_count == 11 && f.alternate_ids_present);
    for (auto n : {0U, 2U}) {
        std::uint64_t data;
        auto body = *BitReader::from_range(f.range(f.elements[n].body));
        CHECK(body.read(11, data) && data == 0x52b);
    }
    const auto& t = std::get<OamdTrim>(f.elements[1].data);
    CHECK(t.warp_mode == 1 && t.reserved == 3 && t.mode == OamdTrimMode::custom);
    CHECK(t.configs.size() == 9 && t.disable_for_object == std::vector<bool>({true, false, true}));
    CHECK(t.configs[0].centre_db == 1.5 && t.configs[0].surround_db == -36 &&
          t.configs[0].height_db == -4.5);
    CHECK(t.configs[0].balance_top_bottom == -.25 && t.configs[0].balance_listener == 1);
    CHECK(t.configs[1].mode == OamdTrimMode::disabled && t.configs[8].mode == OamdTrimMode::defaults);
    CHECK(t.configs[2].centre_db == 6 && !t.configs[2].surround_db && !t.configs[2].balance_listener);

    Bits reserved;
    reserved.put(2, 2);
    reserved.put(0, 2);
    reserved.put(3, 2);
    reserved.put(0, 1);
    const auto res = decode(d, packet(1, dynamic(), {{2, reserved}}));
    CHECK(has(res, OamdIssue::reserved_warp) && has(res, OamdIssue::reserved_trim));
}

void boundaries() {
    OamdDecoder d;
    auto valid = packet(1, dynamic(), {{1, plain_objects()}});
    for (std::size_t n = 0; n < valid.count; ++n) {
        auto r = d.decode({valid.bytes, 0, n});
        CHECK(r.error == OamdError::truncated && r.error_bit == n && r.consumed_bits == 0);
    }
    Bits shifted;
    shifted.put(1, 1);
    shifted.append(valid);
    CHECK(d.decode({shifted.bytes, 1, 9}).error_bit == 9);
    CHECK(d.decode({valid.bytes, 0, valid.count + 1}).error == OamdError::invalid_range);
    Bits header;
    header.put(3, 2);
    header.put(7, 3);
    header.pad();
    auto ver = d.decode(header.range());
    CHECK(ver.error == OamdError::unsupported_version && ver.error_bit == 0);
    // A one-byte object element ends before block_offset_factor; the following
    // trim element begins in the same enclosing payload.
    auto short_element = packet(1, dynamic(), {{1, {}}, {12, {}}});
    auto r = d.decode(short_element.range());
    CHECK(r.error == OamdError::truncated && r.error_bit == 31 && r.frame.elements.empty());
    Bits overflow;
    overflow.put(0, 2);
    overflow.put(0, 5);
    overflow.append(dynamic());
    overflow.put(0, 1);
    overflow.put(1, 4);
    overflow.put(8, 4);
    for (int i = 0; i < 5; ++i) {
        overflow.put(15, 4);
        overflow.put(1, 1);
    }
    overflow.pad();
    CHECK(d.decode(overflow.range()).error_bit == overflow.count);
    Bits no_data;
    no_data.put(0, 2);
    no_data.put(0, 2);
    no_data.put(0, 2);
    no_data.put(0, 1);
    Bits padded = packet(1, dynamic(), {{2, no_data}});
    padded.bytes.back() |= 1;
    r = d.decode(padded.range());
    CHECK(r.error == OamdError::nonzero_padding && r.error_bit == padded.count - 1);
    Bits bad_padding = no_data;
    bad_padding.put(1, 1);
    r = d.decode(packet(1, dynamic(), {{2, bad_padding}}).range());
    CHECK(r.error == OamdError::nonzero_padding && r.error_bit == 31);
    Bits bad_timing;
    bad_timing.put(3, 2);
    r = d.decode(packet(1, dynamic(), {{1, bad_timing}}).range());
    CHECK(r.error == OamdError::reserved_timing && r.error_bit == 24);

    Bits many;
    for (unsigned i = 0; i < 600; ++i) many.put(i, 8);
    std::vector<Element> elements(16, Element{7, {}});
    elements[9].bits = many;
    auto f = decode(d, packet(1, dynamic(), elements));
    CHECK(f.elements.size() == 16 && f.elements[9].declared_bytes == 601);
    auto data = *BitReader::from_range(f.range(f.elements[9].body));
    for (unsigned i = 0; i < 600; ++i) {
        std::uint64_t byte;
        CHECK(data.read(8, byte) && byte == i % 256);
    }
}

void other_codes() {
    OamdDecoder d;
    for (unsigned idx = 0; idx < 16; ++idx) {
        constexpr unsigned ramps[]{32,   64,   128,  256,  320,  480,  1000, 1001,
                                   1024, 1600, 1601, 1602, 1920, 2000, 2002, 2048};
        Bits o;
        o.put(2, 2);
        o.put(31, 5);
        o.put(0, 3);
        o.put(47, 6);
        o.put(3, 2);
        o.put(1, 1);
        o.put(idx, 4);
        o.put(1, 1);
        o.put(0, 1);
        basic(o, 3);
        point(o);
        o.put(0, 1);
        o.put(1, 3);
        o.put(1, 1);
        o.put(1, 2);
        o.put(8, 5);
        o.put(0, 1);
        o.put(0, 1);
        o.put(0, 1);
        const auto f = decode(d, packet(1, dynamic(), {{1, o}}));
        auto& u = objs(f).updates[0];
        CHECK(u.start_sample == 1535 && u.ramp_samples == ramps[idx]);
        CHECK(u.objects[0].gain_db.origin == OamdOrigin::defaulted && u.objects[0].gain_db.value == 0);
        CHECK(u.objects[0].size.value->at(2) == 8.0 / 31);
    }
    Bits o;
    simple_timing(o, 3);
    first(o);
    // Each one-hot mixed group exercises the number of consumed bits.
    o.put(0, 1);
    o.put(2, 2);
    o.put(3, 2);
    o.put(2, 4);
    o.put(7, 3);
    o.put(0, 1);
    o.put(1, 1);
    o.put(0, 1); // reserved horizontal zone
    o.put(0, 1);
    o.put(2, 2);
    o.put(3, 2);
    o.put(4, 4);
    o.put(3, 2);
    o.put(0, 1);
    o.put(0, 1); // reserved size
    auto f = decode(d, packet(1, dynamic(), {{1, o}}));
    CHECK(has(f, OamdIssue::reserved_size) && has(f, OamdIssue::reserved_zone));
    const auto& last = objs(f).updates[2].objects[0];
    CHECK(!last.zones.value && !last.size.value && last.position.value);
}

Bits hex_payload(std::string_view digits) {
    Bits payload;
    for (std::size_t i = 0; i < digits.size(); i += 2) {
        unsigned byte{};
        const auto end = digits.data() + i + 2;
        const auto result = std::from_chars(digits.data() + i, end, byte, 16);
        CHECK(result.ec == std::errc{} && result.ptr == end);
        payload.put(byte, 8);
    }
    return payload;
}

void temporal_predecessor() {
    OamdDecoder d;
    decode(d, hex_payload("01085ca6032889b6cc2000a274a0")); // divergence .825506
    for (const auto* invalid : {"010460a646012889b6cc2050", "010460a646062889b6cc2050"}) {
        const auto result = d.decode(hex_payload(invalid).range());
        CHECK(result.error == OamdError::nonincreasing_update_time);
        CHECK(result.error_bit == 42 && result.consumed_bits == 0 && result.frame.elements.empty());
    }
    const auto after = decode(d, hex_payload("01085ca6032889b6cc2000a068"));
    CHECK(objs(after).updates[0].objects[0].divergence.value == .825506);
    const auto adjacent = decode(d, hex_payload("010460a646072889b6cc2050"));
    const auto& updates = objs(adjacent).updates;
    CHECK(updates[0].start_sample == 211 && updates[1].start_sample == 243);
    CHECK(updates[1].objects[0].gain_db.value == 7 &&
          updates[1].objects[0].gain_db.origin == OamdOrigin::previous_update);
}

void independent_extension_history() {
    const auto reuse = hex_payload("01085ca6032889b6cc2000a068");
    OamdDecoder d;
    const auto ambiguous = decode(d, hex_payload("010c5ca6032889b6cc20002e53019446cb66100051194000"));
    CHECK(has(ambiguous, OamdIssue::ambiguous_object_element));
    CHECK(std::holds_alternative<std::monostate>(ambiguous.elements[2].data));
    for (unsigned i = 0; i < 2; ++i) {
        const auto& state = objs(ambiguous, i).updates[0].objects[0];
        CHECK(!state.position.value && state.position.origin == OamdOrigin::unresolved_extension);
        CHECK(!state.precision_fifths && state.standard_position().value);
        CHECK((state.standard_position().value->coarse == std::array{i == 0 ? 13 : 44, 45, 3}));
        CHECK(state.divergence.value == 0 && state.divergence.origin == OamdOrigin::defaulted);
    }
    const auto zeros = decode(d, reuse);
    CHECK(objs(zeros).updates[0].objects[0].divergence.value == 0);
    decode(d, hex_payload("01085ca6032889b6cc2000a274a0"));
    const auto orphan = decode(d, hex_payload("0105446500")); // precision only, no object updates
    CHECK(has(orphan, OamdIssue::missing_object_element));
    CHECK(std::holds_alternative<std::monostate>(orphan.elements[0].data));
    const auto after = decode(d, reuse);
    const auto& value = objs(after).updates[0].objects[0].divergence;
    CHECK(value.origin == OamdOrigin::previous_update && value.value == .825506);
    decode(d, hex_payload("010544e940")); // divergent orphan hides the precision flag as well
    const auto unknown = decode(d, reuse);
    const auto& unresolved = objs(unknown).updates[0].objects[0].divergence;
    CHECK(!unresolved.value && unresolved.origin == OamdOrigin::unresolved_extension);
    CHECK(objs(unknown).updates[0].objects[0].divergence_reused);

    const auto reserved = decode(d, hex_payload("01085400045f7e0100a27c20"));
    const auto& direct = objs(reserved).updates[0].objects[0];
    CHECK(!direct.divergence.value && direct.divergence.origin == OamdOrigin::reserved);
    CHECK(!direct.divergence_reused);
    const auto inherited = decode(d, reuse);
    const auto& copied = objs(inherited).updates[0].objects[0];
    CHECK(!copied.divergence.value && copied.divergence.origin == OamdOrigin::reserved);
    CHECK(copied.divergence_reused);
    // Two divergence extensions compete, even though only one signalled reuse.
    const auto duplicate = decode(d, hex_payload("010c5400045f7e0100a066503400"));
    const auto& conflict = objs(duplicate).updates[0].objects[0];
    CHECK(has(duplicate, OamdIssue::ambiguous_extension));
    CHECK(!conflict.divergence.value && conflict.divergence.origin == OamdOrigin::unresolved_extension);
    CHECK(!conflict.divergence_reused);
}

void resolved_precision_origin() {
    OamdDecoder d;
    const auto reduced = decode(d, hex_payload("010860a641022889b6cc2050a23280"));
    const auto& updates = objs(reduced).updates;
    CHECK(updates[0].start_sample == 51 && updates[1].start_sample == 83);
    CHECK(near(updates[0].objects[0].position.value->coordinates[0], 13.4 / 62));
    CHECK(near(updates[1].objects[0].position.value->coordinates[0], 13.0 / 62));
    CHECK(updates[1].objects[0].render_mode == OamdUpdateMode::reuse);
    CHECK(updates[1].objects[0].position.origin == OamdOrigin::precision_update);
    CHECK(updates[1].objects[0].standard_position().origin == OamdOrigin::previous_update);

    const auto refined = decode(d, hex_payload("010860a641022889b6cc2050a22940"));
    const auto& finer = objs(refined).updates;
    CHECK(near(finer[1].objects[0].position.value->coordinates[0], 13.4 / 62));
    CHECK(finer[1].objects[0].position.origin == OamdOrigin::precision_update);

    const auto clamped = decode(d, hex_payload("010860a64102288ff6cc2050a23280"));
    const auto& same = objs(clamped).updates;
    CHECK(same[0].objects[0].position.value->coordinates[0] == 1 &&
          same[1].objects[0].position.value->coordinates[0] == 1);
    CHECK(same[1].objects[0].position.origin == OamdOrigin::previous_update);
}

} // namespace
// A property an update reuses from its predecessor across access units
// (divergence mode 1, ETSI TS 103 420 5.6.6.3.4) lives as long as the decoder's
// history. Eight reusing updates in a row keep the value the last coded update
// gave. After reset the same eight updates report missing_predecessor and carry
// no value, although their ramps are zero (complete at once) and each starts an
// access unit: neither restores the property. The first update that codes it
// again is the recovery point; reuse after it keeps the new value.
void reused_property_needs_a_recovery_point() {
    const auto with = [](unsigned mode, unsigned code) {
        Bits ext;
        ext.put(1, 1); // divergence present
        ext.put(1, 1); // object 1: divergence signalled
        ext.put(mode, 2);
        if (mode == 2) ext.put(code, 6);
        ext.put(0, 1); // no precision
        return packet(2, dynamic(true), {{1, plain_objects(2, true)}, {5, ext}});
    };
    const auto coded = with(2, 32), recoded = with(2, 26), reuse = with(1, 0);
    const auto object = [](const OamdFrame& f) -> const OamdObjectState& { return objs(f).updates[0].objects[1]; };
    OamdDecoder d;
    auto f = decode(d, coded);
    CHECK(f.issues.empty() && object(f).divergence.value == .704833 && objs(f).updates[0].ramp_samples == 0);
    for (int unit = 0; unit < 8; ++unit) {
        f = decode(d, reuse);
        CHECK(f.issues.empty() && object(f).divergence_reused && objs(f).updates[0].ramp_samples == 0);
        CHECK(object(f).divergence.origin == OamdOrigin::previous_update && object(f).divergence.value == .704833);
    }
    d.reset();
    for (int unit = 0; unit < 8; ++unit) {
        f = decode(d, reuse);
        CHECK(has(f, OamdIssue::missing_predecessor) && object(f).divergence_reused);
        CHECK(object(f).divergence.origin == OamdOrigin::missing_predecessor && !object(f).divergence.value);
        CHECK(objs(f).updates[0].ramp_samples == 0 && object(f).active && object(f).position.value);
    }
    f = decode(d, recoded);
    CHECK(f.issues.empty() && object(f).divergence.origin == OamdOrigin::signalled &&
          object(f).divergence.value == .500755);
    for (int unit = 0; unit < 2; ++unit) {
        f = decode(d, reuse);
        CHECK(f.issues.empty() && object(f).divergence.value == .500755);
    }
}

int main() {
    try {
        layout();
        program_categories();
        properties_and_timing();
        extensions();
        trim_and_ownership();
        boundaries();
        other_codes();
        temporal_predecessor();
        independent_extension_history();
        resolved_precision_origin();
        reused_property_needs_a_recovery_point();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
