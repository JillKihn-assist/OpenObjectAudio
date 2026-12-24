// SPDX-License-Identifier: Apache-2.0
#include <ooa/ac4_esm.hpp>

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Data = std::vector<std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// MSB-first writer for self-authored TS 103 190-2 tables of contents.
struct Bits {
    Data bytes;
    unsigned bit{};
    Bits& put(unsigned width, std::uint64_t value) {
        for (unsigned i = width; i-- > 0;) {
            if (!(bit % 8)) bytes.push_back(0);
            if ((value >> i) & 1U) bytes.back() |= static_cast<std::uint8_t>(0x80U >> (bit % 8));
            ++bit;
        }
        return *this;
    }
    // variable_bits(width) for values below 2^width.
    Bits& var(unsigned width, unsigned value) {
        CHECK(value < (1U << width));
        return put(width, value).put(1, 0);
    }
    Bits& index(unsigned value) { return value < 3 ? put(2, value) : put(2, 3).var(2, value - 3); }
    void align() { bit = (bit + 7) / 8 * 8; }
};

constexpr unsigned main_pid = 0x100, aux_pid = 0x101, emdf_pid = 0x102;
constexpr std::int64_t frame_ticks = 3600; // 25 fps at 90 kHz.

struct Group {
    std::optional<unsigned> substream{}; // Absent: carried on another PID.
    bool stereo{}, independent{true};
};

struct Presentation {
    std::optional<unsigned> id{};
    unsigned config{};        // 0: M+E and dialogue, 6: EMDF only.
    bool multi_pid{};
    std::vector<unsigned> groups{};
    unsigned substream{};     // ac4_presentation_substream, or the EMDF substream for config 6.
    std::optional<unsigned> emdf{};
    bool independent{true};
    unsigned md_compat{3};
};

struct Toc {
    unsigned sequence{1}, rate_index{2};
    std::optional<std::uint16_t> program{0x1234};
    std::vector<Presentation> presentations{};
    std::vector<Group> groups{};
    std::vector<Data> substreams{};
};

void emdf_info(Bits& b, std::optional<unsigned> substream) {
    b.put(2, 0).put(3, 0); // emdf_version, key_id
    b.put(1, substream.has_value());
    if (substream) b.index(*substream);
    b.put(2, 0).put(2, 0); // emdf_protection without skip bytes
}

Data frame(const Toc& toc) {
    bool iframe = std::all_of(toc.groups.begin(), toc.groups.end(), [](const Group& g) { return g.independent; });
    for (const auto& p : toc.presentations) iframe = iframe && p.independent;
    Bits b;
    b.put(2, 2).put(10, toc.sequence).put(1, 0).put(1, 1).put(4, toc.rate_index).put(1, iframe);
    const auto n = toc.presentations.size();
    if (n == 1) b.put(1, 1);
    else b.put(1, 0).put(1, 1).var(2, static_cast<unsigned>(n - 2));
    b.put(1, 0); // payload_base
    b.put(1, toc.program.has_value());
    if (toc.program) b.put(16, *toc.program).put(1, 0);
    for (const auto& p : toc.presentations) {
        const bool single = p.config == 0 && p.groups.size() == 1;
        b.put(1, single);
        if (!single) b.put(3, p.config);
        b.put(1, 1).put(1, 0); // presentation_version 1
        if (p.config == 6) {
            b.put(2, 1);
            emdf_info(b, p.substream);
            continue;
        }
        b.put(3, p.md_compat).put(1, p.id.has_value());
        if (p.id) b.var(2, *p.id);
        b.put(1, 0); // frame_rate_multiply_info at 25 fps
        emdf_info(b, p.emdf);
        b.put(1, 0); // b_presentation_filter
        if (single) {
            b.put(3, p.groups.at(0));
        } else {
            b.put(1, p.multi_pid).put(3, p.groups.at(0)).put(3, p.groups.at(1));
        }
        b.put(1, 0).put(1, 0); // b_pre_virtualized, b_add_emdf_substreams
        b.put(1, 0).put(1, p.independent).index(p.substream);
    }
    for (const auto& g : toc.groups) {
        b.put(1, g.substream.has_value()).put(1, 0).put(1, 1).put(1, 1); // present, hsf, single, channel coded
        if (g.stereo) b.put(2, 2);
        else b.put(1, 0);
        b.put(1, 0).put(1, 0).put(1, g.independent); // 48 kHz, no bit rate indicator, b_audio_ndot
        if (g.substream) b.index(*g.substream);
        b.put(1, 0); // no content type
    }
    const auto count = static_cast<unsigned>(toc.substreams.size());
    CHECK(count >= 1 && count <= 7);
    if (count < 4) b.put(2, count);
    else b.put(2, 0).var(2, count - 4);
    if (count == 1) b.put(1, 1);
    for (const auto& s : toc.substreams) b.put(1, 0).put(10, s.size());
    b.align();
    Data out{0xac, 0x40, 0, 0};
    out.insert(out.end(), b.bytes.begin(), b.bytes.end());
    for (const auto& s : toc.substreams) out.insert(out.end(), s.begin(), s.end());
    out[2] = static_cast<std::uint8_t>((out.size() - 4) >> 8);
    out[3] = static_cast<std::uint8_t>(out.size() - 4);
    return out;
}

Data audio(std::uint8_t tag, unsigned n) { return {0x00, 0x04, tag, static_cast<std::uint8_t>(n), 0xee}; }

// One payload, ID 1, no configuration fields, discard_unknown set, one byte.
Data emdf_substream(std::uint8_t marker) {
    Bits b;
    b.put(5, 1).put(1, 0).put(1, 0).put(1, 0).put(1, 0).put(1, 1).var(8, 1).put(8, marker).put(5, 0);
    return b.bytes;
}

unsigned sequence(unsigned n) { return n % 1020 + 1; }

struct Options {
    bool aux_independent{true}, main_independent{true};
    std::uint16_t program{0x1234};
    bool aux_stereo{}, main_carries_fr{};
    unsigned aux_md_compat{3};
    bool swap_main_presentations{};
    std::uint8_t aux_tag{0x21};
    std::optional<unsigned> sequence{};
    unsigned rate_index{2};
};

// Main PID: presentation 1 (M+E and English, single PID) and presentation 2
// (shared M+E, French on the auxiliary PID). Both share one presentation
// substream. Presentation 2 also references an EMDF substream.
Data main_frame(unsigned n, const Options& o = {}) {
    Toc t;
    t.sequence = o.sequence.value_or(sequence(n));
    t.rate_index = o.rate_index;
    Presentation one{1, 0, false, {0, 1}, 2};
    Presentation two{2, 0, true, {0, 2}, 2, 3};
    one.independent = two.independent = o.main_independent;
    t.presentations = o.swap_main_presentations ? std::vector{two, one} : std::vector{one, two};
    t.groups = {{0, true, o.main_independent}, {1, false, o.main_independent},
                {o.main_carries_fr ? std::optional<unsigned>{1} : std::nullopt, false, o.main_independent}};
    t.substreams = {audio(0x10, n), audio(0x11, n), {0x1f, static_cast<std::uint8_t>(n)},
                    emdf_substream(static_cast<std::uint8_t>(n))};
    return frame(t);
}

// Auxiliary PID: presentation 2 with the M+E group external and French present.
Data aux_frame(unsigned n, const Options& o = {}) {
    Toc t;
    t.sequence = o.sequence.value_or(sequence(n));
    t.program = o.program;
    t.rate_index = o.rate_index;
    Presentation two{2, 0, true, {0, 1}, 1};
    two.independent = o.aux_independent;
    two.md_compat = o.aux_md_compat;
    t.presentations = {two};
    t.groups = {{std::nullopt, true, o.aux_independent}, {0, o.aux_stereo, o.aux_independent}};
    t.substreams = {audio(o.aux_tag, n), {0x2f, static_cast<std::uint8_t>(n)}};
    return frame(t);
}

// EMDF PID: one EMDF-only presentation (configuration 6).
Data emdf_frame(unsigned n, const Options& o = {}) {
    Toc t;
    t.sequence = o.sequence.value_or(sequence(n));
    t.program.reset(); // The EMDF PID omits the optional program ID.
    t.presentations = {{std::nullopt, 6, false, {}, 0}};
    t.substreams = {emdf_substream(static_cast<std::uint8_t>(0x80 | n))};
    return frame(t);
}

Ac4EsmAssembler assembler(unsigned id, bool aux = true, bool emdf = true, std::size_t window = 8) {
    Ac4EsmAssembler a({id, window});
    CHECK(a.add_stream(main_pid, Ac4EsmRole::audio).empty());
    if (aux) CHECK(a.add_stream(aux_pid, Ac4EsmRole::audio).empty());
    if (emdf) CHECK(a.add_stream(emdf_pid, Ac4EsmRole::emdf).empty());
    return a;
}

struct Result {
    std::vector<Ac4EsmUnit> units;
    std::vector<Ac4EsmEvent> events;
    void add(Ac4EsmOutput out) {
        CHECK(out.error.empty());
        for (auto& u : out.units) units.push_back(std::move(u));
        for (auto& e : out.events) events.push_back(e);
    }
    std::size_t count(Ac4EsmEventKind kind) const {
        return static_cast<std::size_t>(std::count_if(events.begin(), events.end(),
                                                      [&](const Ac4EsmEvent& e) { return e.kind == kind; }));
    }
    const Ac4EsmEvent* find(Ac4EsmEventKind kind) const {
        const auto it = std::find_if(events.begin(), events.end(), [&](const Ac4EsmEvent& e) { return e.kind == kind; });
        return it == events.end() ? nullptr : &*it;
    }
};

struct Push {
    unsigned pid{};
    std::int64_t pts{};
    Data bytes{};
    bool discontinuity{};
};

std::uint64_t wrap(std::int64_t pts) {
    constexpr std::int64_t modulo = std::int64_t{1} << 33;
    return static_cast<std::uint64_t>(((pts % modulo) + modulo) % modulo);
}

Result run(Ac4EsmAssembler& a, const std::vector<Push>& pushes) {
    Result r;
    for (const auto& p : pushes) r.add(a.push(p.pid, wrap(p.pts), p.bytes, p.discontinuity));
    r.add(a.finish());
    return r;
}

std::vector<Push> stream(unsigned frames, std::int64_t base = 0) {
    std::vector<Push> pushes;
    for (unsigned n = 0; n < frames; ++n) {
        const auto t = base + n * frame_ticks;
        pushes.push_back({main_pid, t, main_frame(n)});
        pushes.push_back({aux_pid, t, aux_frame(n)});
        pushes.push_back({emdf_pid, t, emdf_frame(n)});
    }
    return pushes;
}

// Compact text of everything a unit delivers, for equality across orders.
std::string describe(const Ac4EsmUnit& u) {
    std::string s = std::to_string(u.pts) + "/" + std::to_string(u.segment) + ":";
    const auto bytes = [&](const Ac4EsmPart& p) {
        s += std::to_string(p.pid) + "." + std::to_string(p.substream_index) + "=";
        for (const auto b : p.bytes) s += std::to_string(b) + ",";
        s += ";";
    };
    if (u.presentation_substream) bytes(*u.presentation_substream);
    for (const auto& g : u.groups) {
        s += "g" + std::to_string(g.role) + (g.independent ? "i" : "d");
        for (const auto& p : g.audio) bytes(p);
    }
    for (const auto& e : u.emdf) {
        bytes(e.part);
        for (const auto& p : e.payloads) s += "p" + std::to_string(p.id) + "=" + std::to_string(p.data.at(0)) + ";";
    }
    for (const auto m : u.missing) s += "m" + std::to_string(m);
    return s;
}

std::vector<std::string> describe(const std::vector<Ac4EsmUnit>& units) {
    std::vector<std::string> out;
    for (const auto& u : units) out.push_back(describe(u));
    return out;
}

const Ac4EsmUnit& unit_at(const Result& r, std::int64_t pts) {
    const auto it = std::find_if(r.units.begin(), r.units.end(), [&](const Ac4EsmUnit& u) { return u.pts == pts; });
    CHECK(it != r.units.end());
    return *it;
}

bool has_unit(const Result& r, std::int64_t pts) {
    return std::any_of(r.units.begin(), r.units.end(), [&](const Ac4EsmUnit& u) { return u.pts == pts; });
}

void fixture() {
    // The handwritten TOCs parse as intended before any assembly.
    const auto m = inspect_ac4_frame(main_frame(4), true);
    CHECK(m.error.empty() && m.program_id == 0x1234 && m.programs.size() == 2 && m.substreams.size() == 4);
    CHECK(m.programs[1].multi_pid && m.programs[1].id == 2 && m.programs[1].emdf_substreams == std::vector<unsigned>{3});
    CHECK(!m.groups[2].audio.at(0).substream_index && m.groups[0].audio[0].channel_mode == 1);
    CHECK(m.substreams[0].audio_bytes == 2 && m.substreams[3].byte_count == 4);
    const auto x = inspect_ac4_frame(aux_frame(4), true);
    CHECK(x.error.empty() && x.groups[1].audio.at(0).substream_index == 0 && !x.groups[0].audio[0].substream_index);
    const auto e = inspect_ac4_frame(emdf_frame(4), true);
    CHECK(e.error.empty() && e.programs.at(0).config == 6 && e.programs[0].emdf_substreams == std::vector<unsigned>{0});
    CHECK(!e.program_id);
}

void emdf_payloads() {
    const auto simple = parse_ac4_emdf_payloads(emdf_substream(0x5a));
    CHECK(simple.error.empty() && simple.payloads.size() == 1);
    const auto& p = simple.payloads[0];
    CHECK(p.id == 1 && p.discard_unknown && !p.sample_offset && !p.frame_aligned && p.data == Data{0x5a});
    CHECK(p.data_bit == 19);

    // ID 31 + 2, sample offset 7, duration 2^11 + 5 (two groups), group 1,
    // codec data 0xc3, then priority and proc_allowed. Two payload bytes.
    Bits b;
    b.put(5, 31).var(5, 2);
    b.put(1, 1).var(11, 7);
    b.put(1, 1).put(11, 0).put(1, 1).put(11, 5).put(1, 0);
    b.put(1, 1).var(2, 1);
    b.put(1, 1).put(8, 0xc3);
    b.put(1, 0).put(5, 17).put(2, 2);
    b.var(8, 2).put(8, 0xab).put(8, 0xcd);
    // Frame-aligned payload without a sample offset, duplicate flags set.
    b.put(5, 4).put(1, 0).put(1, 0).put(1, 0).put(1, 0).put(1, 0).put(1, 1).put(1, 1).put(1, 0);
    b.put(5, 3).put(2, 1).var(8, 0);
    b.put(5, 0);
    const auto full = parse_ac4_emdf_payloads(b.bytes);
    CHECK(full.error.empty() && full.payloads.size() == 2);
    const auto& q = full.payloads[0];
    CHECK(q.id == 33 && q.sample_offset == 7 && q.duration == 2048 + 5 && q.group_id == 1 && q.codec_data == 0xc3);
    CHECK(!q.discard_unknown && !q.frame_aligned && q.priority == 17 && q.proc_allowed == 2);
    CHECK((q.data == Data{0xab, 0xcd}));
    const auto& r = full.payloads[1];
    CHECK(r.id == 4 && r.frame_aligned == true && r.create_duplicate && !r.remove_duplicate);
    CHECK(r.priority == 3 && r.proc_allowed == 1 && r.data.empty());

    // A missing terminator or a payload past the end fails.
    CHECK(!parse_ac4_emdf_payloads(Data(b.bytes.begin(), b.bytes.end() - 1)).error.empty());
    Bits over;
    over.put(5, 1).put(5, 1).var(8, 9).put(8, 1);
    CHECK(!parse_ac4_emdf_payloads(over.bytes).error.empty());
    CHECK(parse_ac4_emdf_payloads(Data{0}).payloads.empty() && parse_ac4_emdf_payloads(Data{0}).error.empty());
    CHECK(!parse_ac4_emdf_payloads(Data{}).error.empty());
}

void in_order() {
    auto a = assembler(2);
    const auto r = run(a, stream(12));
    CHECK(r.events.empty() && r.units.size() == 12);
    for (unsigned n = 0; n < 12; ++n) {
        const auto& u = r.units[n];
        CHECK(u.pts == n * frame_ticks && u.segment == 0 && u.independent && u.missing.empty());
        CHECK(u.presentation.id == 2 && u.program_id == 0x1234 && u.frame.sequence_counter == sequence(n));
        CHECK(u.presentation_substream && u.presentation_substream->pid == main_pid);
        CHECK(u.presentation_substream->bytes == (Data{0x1f, static_cast<std::uint8_t>(n)}));
        CHECK(u.groups.size() == 2 && u.groups[0].pid == main_pid && u.groups[1].pid == aux_pid);
        const auto& me = u.groups[0].audio.at(0);
        CHECK(me.substream_index == 0 && me.bytes == audio(0x10, n) && me.audio_offset == 2 && me.audio_bytes == 2);
        CHECK(u.groups[1].audio.at(0).bytes == audio(0x21, n) && u.groups[1].description.audio[0].channel_mode == 0);
        // Both EMDF substreams belong to this instant only.
        CHECK(u.emdf.size() == 2 && u.emdf[0].part.pid == main_pid && u.emdf[1].part.pid == emdf_pid);
        CHECK(u.emdf[0].payloads.at(0).data == Data{static_cast<std::uint8_t>(n)});
        CHECK(u.emdf[1].payloads.at(0).data == Data{static_cast<std::uint8_t>(0x80 | n)});
    }

    // Presentation 1 is complete on the main PID. The other PIDs still
    // contribute their EMDF-only presentation but no audio.
    auto one = assembler(1);
    const auto local = run(one, stream(10));
    CHECK(local.events.empty() && local.units.size() == 10);
    for (const auto& u : local.units) {
        CHECK(u.groups.size() == 2 && u.groups[0].pid == main_pid && u.groups[1].pid == main_pid);
        CHECK(u.groups[1].audio.at(0).bytes.at(2) == 0x11 && u.emdf.size() == 1 && u.emdf[0].part.pid == emdf_pid);
    }

    // The selection is resolved by ID when the TOC order changes.
    auto swapped = assembler(2);
    auto pushes = stream(10);
    Options o;
    o.swap_main_presentations = true;
    for (auto& p : pushes)
        if (p.pid == main_pid && (p.pts / frame_ticks) % 2) p.bytes = main_frame(static_cast<unsigned>(p.pts / frame_ticks), o);
    const auto mixed = run(swapped, pushes);
    CHECK(mixed.events.empty());
    CHECK(mixed.units.size() == 10);
    for (unsigned n = 0; n < 10; ++n) CHECK(describe(mixed.units[n]) == describe(r.units[n]));

    // Two frames in one PES payload take their times from the frame rate.
    auto packed = assembler(2);
    std::vector<Push> together;
    for (unsigned n = 0; n < 12; n += 2) {
        auto bytes = main_frame(n);
        const auto next = main_frame(n + 1);
        bytes.insert(bytes.end(), next.begin(), next.end());
        together.push_back({main_pid, n * frame_ticks, bytes});
        for (unsigned k = n; k < n + 2; ++k) {
            together.push_back({aux_pid, k * frame_ticks, aux_frame(k)});
            together.push_back({emdf_pid, k * frame_ticks, emdf_frame(k)});
        }
    }
    const auto both = run(packed, together);
    CHECK(both.events.empty() && describe(both.units) == describe(r.units));
}

void out_of_order() {
    auto reference = assembler(2);
    const auto expected = describe(run(reference, stream(16)).units);

    // Auxiliary frames three instants early, EMDF two instants late and
    // adjacent main frames swapped, all within the eight-frame window.
    std::vector<Push> pushes;
    const auto t = [](unsigned n) { return static_cast<std::int64_t>(n) * frame_ticks; };
    for (unsigned n = 0; n < 16 + 3; ++n) {
        if (n < 16) {
            const unsigned m = n % 4 == 2 ? n + 1 : n % 4 == 3 ? n - 1 : n;
            pushes.push_back({main_pid, t(m), main_frame(m)});
        }
        if (n + 3 < 16 + 3 && n < 16) pushes.push_back({aux_pid, t(n), aux_frame(n)});
        if (n >= 2 && n - 2 < 16) pushes.push_back({emdf_pid, t(n - 2), emdf_frame(n - 2)});
    }
    // Move every auxiliary push three places ahead of its main frame.
    std::vector<Push> early;
    std::vector<Push> rest;
    for (auto& p : pushes) (p.pid == aux_pid ? early : rest).push_back(p);
    std::vector<Push> order;
    for (std::size_t i = 0, k = 0; i < rest.size(); ++i) {
        while (k < early.size() && early[k].pts <= rest[i].pts + 3 * frame_ticks) order.push_back(early[k++]);
        order.push_back(rest[i]);
        if (i + 1 == rest.size()) while (k < early.size()) order.push_back(early[k++]);
    }
    // The order really is mixed: each PID arrives ahead of others.
    std::size_t inversions{};
    for (std::size_t i = 1; i < order.size(); ++i) inversions += order[i].pts < order[i - 1].pts;
    CHECK(order.size() == 48 && inversions >= 16);
    auto a = assembler(2);
    const auto r = run(a, order);
    CHECK(r.events.empty() && r.units.size() == 16);
    CHECK(describe(r.units) == expected);

    // A frame older than the delivered instants is late, not reordered.
    auto small = assembler(2, true, true, 2);
    auto late = stream(8);
    const auto moved = std::find_if(late.begin(), late.end(), [](const Push& p) { return p.pid == aux_pid && p.pts == 2 * frame_ticks; });
    const auto aux2 = *moved;
    late.erase(moved);
    late.push_back(aux2);
    const auto s = run(small, late);
    CHECK(s.count(Ac4EsmEventKind::late) == 1 && s.find(Ac4EsmEventKind::late)->pid == aux_pid);
    CHECK(!has_unit(s, 2 * frame_ticks) && s.find(Ac4EsmEventKind::gap)->pts == 2 * frame_ticks);
}

void early_auxiliary() {
    // Reject a foreign programme or clock at the first instant regardless
    // of which PID provides the first PES. Recover at the next instant.
    for (const auto& bad : {Options{.program = 0x4321}, Options{.rate_index = 1}}) {
        auto a = assembler(2, true, false);
        const auto r = run(a, {{aux_pid, 0, aux_frame(0, bad)}, {main_pid, 0, main_frame(0)},
                               {aux_pid, frame_ticks, aux_frame(1)}, {main_pid, frame_ticks, main_frame(1)}});
        CHECK(r.count(Ac4EsmEventKind::invalid) == 1 && r.find(Ac4EsmEventKind::invalid)->pid == aux_pid);
        CHECK(r.count(Ac4EsmEventKind::gap) == 1 && r.units.size() == 1);
        CHECK(r.units[0].pts == frame_ticks && r.units[0].groups[1].audio[0].bytes == audio(0x21, 1));
    }

    // The auxiliary arrives on the other side of the wrap before the
    // first primary PTS. A retransmission must not consume another slot.
    constexpr auto wrap_at = std::int64_t{1} << 33;
    auto b = assembler(2, true, false, 2);
    const auto w = run(b, {{aux_pid, 0, aux_frame(1)}, {aux_pid, frame_ticks, aux_frame(2)},
                           {aux_pid, frame_ticks, aux_frame(2)}, {main_pid, wrap_at - frame_ticks, main_frame(0)},
                           {aux_pid, wrap_at - frame_ticks, aux_frame(0)}, {main_pid, 0, main_frame(1)},
                           {main_pid, frame_ticks, main_frame(2)}});
    CHECK(w.count(Ac4EsmEventKind::duplicate) == 1 && w.events.size() == 1 && w.units.size() == 3);
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(w.units[i].pts == wrap_at - frame_ticks + i * frame_ticks);
        CHECK(w.units[i].groups[1].audio[0].bytes == audio(0x21, i));
    }

    // Earlier unpaired payloads cannot supply a new segment even when
    // its first timestamp is the exact time the previous PID predicted.
    auto c = assembler(2);
    const auto cut = run(c, {{main_pid, 0, main_frame(0)}, {aux_pid, 0, aux_frame(0)}, {emdf_pid, 0, emdf_frame(0)},
                             {emdf_pid, frame_ticks, emdf_frame(1)}, {main_pid, frame_ticks, main_frame(9), true},
                             {aux_pid, frame_ticks, aux_frame(9)}});
    CHECK(cut.count(Ac4EsmEventKind::stale) == 1 && cut.count(Ac4EsmEventKind::missing_emdf) == 1);
    CHECK(cut.units.size() == 2 && cut.units[1].segment == 1 && cut.units[1].emdf.size() == 1);
    CHECK(cut.units[1].emdf[0].payloads.at(0).data == Data{9});

    // A signalled cut can reach the auxiliary first, even if its clock
    // jumps behind the last delivered instant on the old segment.
    auto d = assembler(2, true, false, 1);
    const auto early = run(d, {{main_pid, 90000, main_frame(0)}, {aux_pid, 90000, aux_frame(0)},
                               {main_pid, 93600, main_frame(1)}, {aux_pid, 93600, aux_frame(1)},
                               {aux_pid, 0, aux_frame(9), true}, {main_pid, 0, main_frame(9), true}});
    CHECK(early.events.size() == 1 && early.count(Ac4EsmEventKind::discontinuity) == 1);
    CHECK(early.units.size() == 3 && early.units[2].segment == 1);
    CHECK(early.units[2].groups[1].audio[0].bytes == audio(0x21, 9));

    // A primary from the old segment can still arrive between the flags.
    auto overlap = assembler(2, true, false);
    const auto repeated = run(overlap, {{main_pid, 0, main_frame(0)}, {aux_pid, 0, aux_frame(0)},
                                       {aux_pid, frame_ticks, aux_frame(9), true},
                                       {main_pid, frame_ticks, main_frame(1)},
                                       {main_pid, frame_ticks, main_frame(9), true}});
    CHECK(repeated.count(Ac4EsmEventKind::gap) == 1 && repeated.units.size() == 2);
    CHECK(repeated.units[1].segment == 1 && repeated.units[1].groups[1].audio[0].bytes == audio(0x21, 9));
}

void duplicates() {
    auto reference = assembler(2);
    const auto expected = describe(run(reference, stream(12)).units);

    // Every auxiliary frame twice, and one main frame again after delivery.
    std::vector<Push> pushes;
    for (const auto& p : stream(12)) {
        pushes.push_back(p);
        if (p.pid == aux_pid) pushes.push_back(p);
    }
    pushes.push_back({main_pid, 5 * frame_ticks, main_frame(5)});
    auto a = assembler(2);
    const auto r = run(a, pushes);
    CHECK(r.count(Ac4EsmEventKind::duplicate) == 13 && r.events.size() == 13);
    CHECK(describe(r.units) == expected);

    // Different bytes for one pending instant drop the instant. The
    // following dependent French frames wait for the next independent one.
    std::vector<Push> conflict;
    Options dependent;
    dependent.aux_independent = false;
    Options other;
    other.aux_tag = 0x22;
    for (unsigned n = 0; n < 14; ++n) {
        const auto t = n * frame_ticks;
        conflict.push_back({main_pid, t, main_frame(n)});
        conflict.push_back({aux_pid, t, aux_frame(n, n == 5 || n == 6 ? dependent : Options{})});
        if (n == 4) conflict.push_back({aux_pid, t, aux_frame(n, other)});
        conflict.push_back({emdf_pid, t, emdf_frame(n)});
    }
    auto first = assembler(2, true, false, 1);
    const auto early = run(first, {{aux_pid, 0, aux_frame(0)}, {aux_pid, 0, aux_frame(0, other)},
                                   {main_pid, 0, main_frame(0)}});
    CHECK(early.units.empty() && early.count(Ac4EsmEventKind::conflict) == 1 && early.count(Ac4EsmEventKind::gap) == 1);

    auto b = assembler(2);
    const auto c = run(b, conflict);
    CHECK(c.count(Ac4EsmEventKind::conflict) == 1 && c.find(Ac4EsmEventKind::conflict)->pts == 4 * frame_ticks);
    CHECK(c.find(Ac4EsmEventKind::gap)->pts == 4 * frame_ticks && c.count(Ac4EsmEventKind::restart) == 2);
    CHECK(!has_unit(c, 4 * frame_ticks) && !has_unit(c, 5 * frame_ticks) && !has_unit(c, 6 * frame_ticks));
    CHECK(c.units.size() == 11 && unit_at(c, 7 * frame_ticks).groups[1].audio[0].bytes == audio(0x21, 7));
}

void missing() {
    // French frame 5 missing, dependent French frames 6 and 7, EMDF frame
    // 3 missing, main frame 10 missing.
    std::vector<Push> pushes;
    Options dependent;
    dependent.aux_independent = false;
    for (unsigned n = 0; n < 16; ++n) {
        const auto t = n * frame_ticks;
        if (n != 10) pushes.push_back({main_pid, t, main_frame(n)});
        if (n != 5) pushes.push_back({aux_pid, t, aux_frame(n, n == 6 || n == 7 ? dependent : Options{})});
        if (n != 3) pushes.push_back({emdf_pid, t, emdf_frame(n)});
    }
    auto a = assembler(2);
    const auto r = run(a, pushes);

    // The EMDF gap is reported. Frame 2's EMDF is not reused for frame 3.
    const auto& three = unit_at(r, 3 * frame_ticks);
    CHECK(three.missing == std::vector<unsigned>{emdf_pid} && three.emdf.size() == 1);
    CHECK(three.emdf[0].part.pid == main_pid && three.emdf[0].payloads.at(0).data == Data{3});
    CHECK(r.count(Ac4EsmEventKind::missing_emdf) == 1 && r.find(Ac4EsmEventKind::missing_emdf)->pts == 3 * frame_ticks);

    // French 5 missing: no unit. Dependent 6 and 7 wait. 8 restarts.
    const auto gap = std::find_if(r.events.begin(), r.events.end(), [](const Ac4EsmEvent& e) {
        return e.kind == Ac4EsmEventKind::gap && e.pts == 5 * frame_ticks;
    });
    CHECK(gap != r.events.end() && gap->reason == "missing AC-4 substream group");
    CHECK(r.count(Ac4EsmEventKind::restart) == 2 && !has_unit(r, 6 * frame_ticks) && !has_unit(r, 7 * frame_ticks));
    CHECK(unit_at(r, 8 * frame_ticks).groups[1].audio[0].bytes == audio(0x21, 8));

    // Main frame 10 missing: the held frames of the other PIDs are stale.
    const auto hole = std::find_if(r.events.begin(), r.events.end(), [](const Ac4EsmEvent& e) {
        return e.kind == Ac4EsmEventKind::gap && e.reason == "missing AC-4 frames";
    });
    CHECK(hole != r.events.end() && hole->pts == 10 * frame_ticks);
    CHECK(r.count(Ac4EsmEventKind::stale) == 2 && !has_unit(r, 10 * frame_ticks) && has_unit(r, 11 * frame_ticks));
    CHECK(r.units.size() == 12);
    for (const auto& u : r.units) {
        const auto n = static_cast<unsigned>(u.pts / frame_ticks);
        for (const auto& e : u.emdf) CHECK((e.payloads.at(0).data[0] & 0x7f) == n);
        for (const auto& g : u.groups) CHECK(g.audio.at(0).bytes.at(3) == n);
    }

    // The dependent auxiliary loses history when its own counter skips
    // even if timestamps and the primary counter are consecutive.
    auto aux = assembler(2, true, false);
    const auto skipped = run(aux, {{main_pid, 0, main_frame(0)}, {aux_pid, 0, aux_frame(0)},
                                   {main_pid, frame_ticks, main_frame(1)}, {aux_pid, frame_ticks, aux_frame(2, dependent)},
                                   {main_pid, 2 * frame_ticks, main_frame(2)}, {aux_pid, 2 * frame_ticks, aux_frame(3)}});
    CHECK(skipped.units.size() == 2 && !has_unit(skipped, frame_ticks));
    CHECK(skipped.count(Ac4EsmEventKind::restart) == 1 && skipped.find(Ac4EsmEventKind::restart)->pid == aux_pid);

    // A dependent main start waits for an independent frame.
    std::vector<Push> start;
    Options main_dependent;
    main_dependent.main_independent = false;
    for (unsigned n = 0; n < 10; ++n) {
        const auto t = n * frame_ticks;
        start.push_back({main_pid, t, main_frame(n, n < 2 ? main_dependent : Options{})});
        start.push_back({aux_pid, t, aux_frame(n)});
        start.push_back({emdf_pid, t, emdf_frame(n)});
    }
    auto b = assembler(2);
    const auto s = run(b, start);
    CHECK(s.count(Ac4EsmEventKind::restart) == 2 && s.units.size() == 8 && s.units[0].pts == 2 * frame_ticks);
}

void source_history() {
    // The counter, audio source and presentation substream each have
    // their own identity, even when the PID and presentation ID are stable.
    const auto local = [](unsigned seq, unsigned track, unsigned metadata, bool independent) {
        Toc t;
        t.sequence = seq;
        t.presentations = {{1, 0, false, {0}, metadata, {}, independent}};
        t.groups = {{track, true, independent}};
        t.substreams.resize(4, {0xff});
        t.substreams[track] = audio(0x10, seq);
        t.substreams[metadata] = {0x1f};
        return frame(t);
    };
    for (bool move_audio : {true, false}) {
        auto a = assembler(1, false, false);
        const unsigned track = move_audio ? 1 : 0;
        const unsigned metadata = move_audio ? 2 : 3;
        const auto r = run(a, {{main_pid, 0, local(1020, 0, 2, true)},
                               {main_pid, frame_ticks, local(1, 0, 2, false)},
                               {main_pid, 2 * frame_ticks, local(2, track, metadata, false)},
                               {main_pid, 3 * frame_ticks, local(3, track, metadata, true)}});
        CHECK(r.units.size() == 3 && r.events.size() == 1);
        CHECK(r.events[0].kind == Ac4EsmEventKind::restart && r.events[0].pts == 2 * frame_ticks);
        CHECK(!r.units[1].independent && r.units[2].independent);
        CHECK(r.units[2].groups[0].audio[0].substream_index == track);
        CHECK(r.units[2].presentation_substream->substream_index == metadata);
    }
}

void clock_jumps() {
    // Forward jump of ten seconds without a transport flag. The French
    // frame of the last old instant arrives after the jump.
    std::vector<Push> pushes;
    const std::int64_t jump = 900000;
    Push delayed{};
    for (unsigned n = 0; n < 14; ++n) {
        const auto t = (n < 6 ? 0 : jump) + n * frame_ticks;
        pushes.push_back({main_pid, t, main_frame(n)});
        if (n == 5) {
            delayed = {aux_pid, t, aux_frame(n)};
        } else {
            pushes.push_back({aux_pid, t, aux_frame(n)});
        }
        if (n == 6) pushes.push_back(delayed);
        pushes.push_back({emdf_pid, t, emdf_frame(n)});
    }
    auto a = assembler(2);
    const auto r = run(a, pushes);
    CHECK(r.count(Ac4EsmEventKind::discontinuity) == 1 && r.find(Ac4EsmEventKind::discontinuity)->pts == jump + 6 * frame_ticks);
    CHECK(!has_unit(r, 5 * frame_ticks) && r.find(Ac4EsmEventKind::gap)->pts == 5 * frame_ticks);
    CHECK(r.count(Ac4EsmEventKind::late) + r.count(Ac4EsmEventKind::stale) == 1);
    CHECK(r.units.size() == 13);
    for (const auto& u : r.units) {
        const bool after = u.pts >= jump;
        const auto n = static_cast<unsigned>((u.pts - (after ? jump : 0)) / frame_ticks);
        CHECK(u.segment == (after ? 1U : 0U) && u.groups[1].audio.at(0).bytes.at(3) == n);
    }

    // Back to the old timeline, then one late frame of the segment that
    // just ended. The late frame never starts another segment.
    std::vector<Push> back;
    for (unsigned n = 0; n < 10; ++n) {
        const auto t = (n < 5 ? jump : 0) + n * frame_ticks;
        back.push_back({main_pid, t, main_frame(n)});
        back.push_back({aux_pid, t, aux_frame(n)});
        back.push_back({emdf_pid, t, emdf_frame(n)});
        if (n == 6) back.push_back({main_pid, jump + 4 * frame_ticks + 1, main_frame(4, Options{.aux_tag = 0x21, .sequence = 99})});
    }
    auto b = assembler(2);
    const auto s = run(b, back);
    CHECK(s.count(Ac4EsmEventKind::discontinuity) == 1 && s.count(Ac4EsmEventKind::late) == 1);
    CHECK(s.units.size() == 10 && s.units[5].segment == 1 && s.units[5].pts == 5 * frame_ticks);

    // A source that loops back to the start after a full window is a
    // new segment, not a run of late frames.
    std::vector<Push> loop;
    for (unsigned n = 0; n < 30; ++n) {
        const auto t = n < 10 ? n * frame_ticks : n < 20 ? jump + n * frame_ticks : (n - 20) * frame_ticks;
        loop.push_back({main_pid, t, main_frame(n)});
        loop.push_back({aux_pid, t, aux_frame(n)});
        loop.push_back({emdf_pid, t, emdf_frame(n)});
    }
    auto l = assembler(2);
    const auto looped = run(l, loop);
    CHECK(looped.count(Ac4EsmEventKind::discontinuity) == 2 && looped.units.size() == 30);
    CHECK(looped.events.size() == 2 && looped.units[20].segment == 2 && looped.units[20].pts == 0);

    // PTS wraps at 2^33 without a discontinuity.
    auto c = assembler(2);
    const std::int64_t near = (std::int64_t{1} << 33) - 3 * frame_ticks;
    const auto w = run(c, stream(8, near));
    CHECK(w.events.empty() && w.units.size() == 8);
    for (unsigned n = 0; n < 8; ++n) CHECK(w.units[n].pts == near + n * frame_ticks && w.units[n].segment == 0);

    // A transport discontinuity flag or a sequence counter of 0 starts a
    // segment even when the times continue.
    auto flagged = stream(10);
    for (auto& p : flagged)
        if (p.pts == 4 * frame_ticks) p.discontinuity = true;
    for (auto& p : flagged)
        if (p.pid == main_pid && p.pts == 7 * frame_ticks) p.bytes = main_frame(7, Options{.sequence = 0});
    // The splice frame again, after its delivery, is only a duplicate.
    flagged.push_back({main_pid, 7 * frame_ticks, main_frame(7, Options{.sequence = 0}), true});
    auto d = assembler(2);
    const auto f = run(d, flagged);
    CHECK(f.count(Ac4EsmEventKind::discontinuity) == 2 && f.units.size() == 10);
    CHECK(f.count(Ac4EsmEventKind::duplicate) == 1 && f.events.size() == 3);
    CHECK(f.units[3].segment == 0 && f.units[4].segment == 1 && f.units[7].segment == 2);
}

void mismatches() {
    const auto replace = [](std::vector<Push> pushes, unsigned n, Data bytes) {
        for (auto& p : pushes)
            if (p.pid == aux_pid && p.pts == n * frame_ticks) p.bytes = bytes;
        return pushes;
    };
    const auto reason_at = [](const Result& r, std::int64_t pts) {
        for (const auto& e : r.events)
            if (e.kind == Ac4EsmEventKind::gap && e.pts == pts) return e.reason;
        return std::string_view{};
    };
    const auto t = 3 * frame_ticks;

    auto a = assembler(2);
    const auto program = run(a, replace(stream(8), 3, aux_frame(3, Options{.program = 0x4321})));
    CHECK(program.find(Ac4EsmEventKind::invalid)->reason == "mismatched AC-4 program ID across PIDs");
    CHECK(reason_at(program, t) == "missing AC-4 substream group" && program.units.size() == 7);

    auto b = assembler(2);
    const auto stereo = run(b, replace(stream(8), 3, aux_frame(3, Options{.aux_stereo = true})));
    CHECK(reason_at(stereo, t) == "mismatched AC-4 substream group across PIDs");

    auto c = assembler(2);
    const auto compat = run(c, replace(stream(8), 3, aux_frame(3, Options{.aux_md_compat = 4})));
    CHECK(reason_at(compat, t) == "mismatched AC-4 presentation across PIDs");

    auto d = assembler(2);
    auto twice = stream(8);
    for (auto& p : twice)
        if (p.pid == main_pid && p.pts == t) p.bytes = main_frame(3, Options{.main_carries_fr = true});
    const auto both = run(d, twice);
    CHECK(reason_at(both, t) == "AC-4 substream group carried on several PIDs");

    auto e = assembler(7);
    const auto absent = run(e, stream(4));
    CHECK(absent.units.empty() && absent.count(Ac4EsmEventKind::gap) == 4);

    // Multiple presentations may share a source. Two roles in one
    // selected presentation cannot expand the same physical audio twice.
    Toc repeated;
    repeated.presentations = {{1, 0, false, {0, 0}, 1}};
    repeated.groups = {{0, true, true}};
    repeated.substreams = {audio(0x10, 0), {0x1f}};
    auto aliases = assembler(1, false, false);
    const auto repeated_role = run(aliases, {{main_pid, 0, frame(repeated)}});
    CHECK(repeated_role.units.empty() && repeated_role.count(Ac4EsmEventKind::gap) == 1);

    // A regular audio presentation on a PID registered for standalone
    // EMDF cannot supply metadata via an unrelated presentation ID.
    auto wrong = assembler(2);
    const auto misbound = run(wrong, {{main_pid, 0, main_frame(0)}, {aux_pid, 0, aux_frame(0)},
                                      {emdf_pid, 0, main_frame(9)}});
    CHECK(misbound.units.size() == 1 && misbound.units[0].emdf.size() == 1);
    CHECK(misbound.units[0].emdf[0].part.pid == main_pid);
    CHECK(misbound.count(Ac4EsmEventKind::invalid) == 1 && misbound.count(Ac4EsmEventKind::missing_emdf) == 1);

    // A corrupted PES payload is reported and its instant is incomplete.
    auto f = assembler(2);
    auto broken = stream(8);
    for (auto& p : broken)
        if (p.pid == aux_pid && p.pts == t) p.bytes.resize(p.bytes.size() - 1);
    const auto truncated = run(f, broken);
    CHECK(truncated.find(Ac4EsmEventKind::invalid)->pid == aux_pid && !has_unit(truncated, t));
}

void api() {
    Ac4EsmAssembler a({1, 8});
    CHECK(!a.add_stream(emdf_pid, Ac4EsmRole::emdf).empty());
    CHECK(a.add_stream(main_pid, Ac4EsmRole::audio).empty());
    CHECK(!a.add_stream(main_pid, Ac4EsmRole::emdf).empty());
    CHECK(!a.add_stream(0x2000, Ac4EsmRole::audio).empty());
    CHECK(!a.push(aux_pid, 0, main_frame(0)).error.empty());
    CHECK(!a.push(main_pid, std::uint64_t{1} << 33, main_frame(0)).error.empty());
    CHECK(a.push(main_pid, 0, {}).events.at(0).kind == Ac4EsmEventKind::invalid);
    CHECK(a.push(main_pid, 0, main_frame(0)).error.empty());
    CHECK(!a.add_stream(aux_pid, Ac4EsmRole::audio).empty());
    const auto done = a.finish();
    CHECK(done.units.size() == 1 && done.events.empty());
    auto packed = main_frame(1);
    packed.push_back(0xac);
    const auto partial = run(a, {{main_pid, frame_ticks, packed}});
    CHECK(partial.units.size() == 1 && partial.count(Ac4EsmEventKind::invalid) == 1);
    CHECK(partial.find(Ac4EsmEventKind::invalid)->pts == 2 * frame_ticks);
    Data rates;
    for (unsigned i = 0; i < 6; ++i) {
        Options options;
        options.rate_index = i < 4 ? 0 : 1; // 24000/1001, then 24 fps.
        if (i == 4) options.sequence = 0;
        const auto bytes = main_frame(i, options);
        rates.insert(rates.end(), bytes.begin(), bytes.end());
    }
    const auto switched = run(a, {{main_pid, 0, rates}});
    CHECK(switched.units.size() == 6 && switched.count(Ac4EsmEventKind::discontinuity) == 1);
    for (unsigned i = 0; i < 5; ++i) CHECK(switched.units[i].pts == i * 90000LL * 1001 / 24000);
    CHECK(switched.units.back().pts == 15015 + 3750);
    Ac4EsmAssembler wide({2, 65});
    CHECK(!wide.add_stream(main_pid, Ac4EsmRole::audio).empty());
}

} // namespace

int main() try {
    fixture();
    emdf_payloads();
    in_order();
    out_of_order();
    early_auxiliary();
    duplicates();
    missing();
    source_history();
    clock_jumps();
    mismatches();
    api();
    std::cout << "ac4_esm tests passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
