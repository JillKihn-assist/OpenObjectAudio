// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_segments.hpp>

#include "container/mp4_index.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace ooa {
namespace {

using mp4::Box;
using mp4::code;
using mp4::find;
using mp4::full_box;

struct Problem {
    TruehdFeedStatus status;
    std::uint64_t offset;
    std::string message;
};
[[noreturn]] void invalid(std::uint64_t offset, std::string message) {
    throw Problem{TruehdFeedStatus::invalid_data, offset, std::move(message)};
}
[[noreturn]] void unsupported(std::uint64_t offset, std::string message) {
    throw Problem{TruehdFeedStatus::unsupported, offset, std::move(message)};
}

// The shared MP4 helpers report through their own exception type.
template<class Step> auto guarded(Step&& step) {
    try {
        return step();
    } catch (const mp4::Failure& failure) {
        throw Problem{failure.status == mp4::Issue::unsupported ? TruehdFeedStatus::unsupported
                                                                : TruehdFeedStatus::invalid_data,
                      failure.offset, failure.message};
    }
}

TruehdFeedResult accepted(std::uint64_t segment) {
    TruehdFeedResult result;
    result.segment = segment;
    return result;
}

std::uint64_t fnv(std::span<const std::uint8_t> bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto byte : bytes) hash = (hash ^ byte) * 0x100000001b3ULL;
    return hash;
}

struct Rate {
    unsigned frames, code;
};
std::optional<Rate> truehd_rate(std::uint64_t rate) {
    for (unsigned shift = 0; shift <= 2; ++shift) {
        if (rate == (48000u << shift)) return Rate{40u << shift, shift};
        if (rate == (44100u << shift)) return Rate{40u << shift, 8 + shift};
    }
    return {};
}

struct Defaults {
    std::uint32_t description{1}, duration{}, size{};
};

struct Unit {
    std::uint64_t offset, decode_time;
    std::uint32_t size, duration;
    bool major;
};

struct Fragment {
    std::uint64_t offset, size, hash; // moof through mdat.
    std::uint64_t sequence, tfdt;
    std::size_t first, count; // Units of the selected track.
};

struct Parsed {
    std::vector<Fragment> fragments;
    std::vector<Unit> units;
};

struct Track {
    TruehdTrackFormat format;
    unsigned rate_code{};
    std::map<std::uint32_t, Defaults> trex;
};

// One level of sidx for the selected track. Each reference covers whole
// moof/mdat pairs that follow it in the same segment.
struct Index {
    std::uint64_t offset, next_byte, time;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> references; // size, duration
};

Track read_init(std::span<const std::uint8_t> init, std::uint32_t wanted) {
    return guarded([&] {
        Track out;
        const auto top = mp4::children(init, 0);
        const Box* movie = nullptr;
        for (const auto& box : top) {
            if (box.type == code("moov")) {
                if (movie) invalid(box.offset, "two moov boxes");
                movie = &box;
            } else if (box.type == code("moof") || box.type == code("mdat")) {
                invalid(box.offset, "media in the initialization segment");
            } else if (box.type != code("ftyp") && box.type != code("free") && box.type != code("skip")) {
                unsupported(box.offset, "box " + mp4::fourcc(box.type) + " in the initialization segment");
            }
        }
        if (!movie) invalid(0, "no moov box");
        const auto boxes = mp4::children(movie->body, movie->body_offset);
        if (!find(boxes, code("mvhd"))) invalid(movie->offset, "no mvhd box");
        const auto* extends = find(boxes, code("mvex"));
        if (!extends) unsupported(movie->offset, "not a fragmented movie");
        for (const auto& box : mp4::children(extends->body, extends->body_offset)) {
            if (box.type != code("trex")) continue;
            auto c = box.cursor();
            if (full_box(c).version || c.remaining() != 20) invalid(box.offset, "invalid trex");
            const auto id = c.u32();
            Defaults d{c.u32(), c.u32(), c.u32()};
            if (!id || !out.trex.emplace(id, d).second) invalid(box.offset, "invalid trex track ID");
        }

        std::optional<Box> chosen;
        std::vector<Box> chosen_trak;
        std::set<std::uint32_t> ids;
        for (const auto& trak : boxes) {
            if (trak.type != code("trak")) continue;
            const auto parts = mp4::children(trak.body, trak.body_offset);
            const auto* tkhd = find(parts, code("tkhd"));
            if (!tkhd) invalid(trak.offset, "no tkhd box");
            auto t = tkhd->cursor();
            t.skip(full_box(t).version == 1 ? 16 : 8);
            const auto id = t.u32();
            if (!id || !ids.insert(id).second) invalid(tkhd->offset, "invalid or duplicate MP4 track ID");
            // Each child list must outlive the pointers found in it.
            const auto entries = [&]() -> std::vector<Box> {
                const auto* mdia = find(parts, code("mdia"));
                if (!mdia) return {};
                const auto media = mp4::children(mdia->body, mdia->body_offset);
                const auto* minf = find(media, code("minf"));
                if (!minf) return {};
                const auto info = mp4::children(minf->body, minf->body_offset);
                const auto* stbl = find(info, code("stbl"));
                if (!stbl) return {};
                const auto table = mp4::children(stbl->body, stbl->body_offset);
                const auto* stsd = find(table, code("stsd"));
                if (!stsd) return {};
                auto c = stsd->cursor();
                full_box(c);
                c.u32();
                return mp4::rest(c);
            }();
            const bool mlpa = !entries.empty() && entries.front().type == code("mlpa");
            if (wanted ? id != wanted : !mlpa) continue;
            if (chosen) invalid(trak.offset, "several mlpa tracks; choose one by track ID");
            if (!mlpa) unsupported(trak.offset, "selected track is not mlpa");
            chosen = trak;
            chosen_trak = parts;
            out.format.track_id = id;
        }
        if (!chosen) invalid(movie->offset, wanted ? "no such track" : "no mlpa track");

        const auto& parts = chosen_trak;
        if (const auto* edts = find(parts, code("edts"))) {
            const auto edits = mp4::children(edts->body, edts->body_offset);
            const auto* elst = find(edits, code("elst"));
            if (elst) {
                auto c = elst->cursor();
                const auto version = full_box(c).version;
                if (version > 1) unsupported(elst->offset, "unknown elst version");
                const auto count = c.u32();
                // delay_moov writes a zero-length 1x placeholder.
                const bool placeholder = count == 1 && c.remaining() == (version ? 20u : 12u) &&
                                         !c.uint(version ? 8 : 4) && !c.uint(version ? 8 : 4) && c.u32() == 0x10000;
                if (!placeholder) unsupported(elst->offset, "edit lists are not applied to fed segments");
            }
        }
        const auto* mdia = find(parts, code("mdia"));
        if (!mdia) invalid(chosen->offset, "no mdia box");
        const auto media = mp4::children(mdia->body, mdia->body_offset);
        const auto* mdhd = find(media, code("mdhd"));
        if (!mdhd) invalid(mdia->offset, "no mdhd box");
        auto m = mdhd->cursor();
        m.skip(full_box(m).version == 1 ? 16 : 8);
        out.format.timescale = m.u32();
        if (!out.format.timescale) invalid(mdhd->offset, "zero media timescale");
        const auto* hdlr = find(media, code("hdlr"));
        if (!hdlr) invalid(mdia->offset, "no hdlr box");
        auto h = hdlr->cursor();
        full_box(h);
        h.u32();
        if (h.u32() != code("soun")) invalid(hdlr->offset, "mlpa outside a sound track");
        const auto* minf = find(media, code("minf"));
        if (!minf) invalid(mdia->offset, "no minf box");
        const auto info = mp4::children(minf->body, minf->body_offset);
        const auto* stbl = find(info, code("stbl"));
        if (!stbl) invalid(minf->offset, "no stbl box");
        const auto table = mp4::children(stbl->body, stbl->body_offset);
        for (const auto type : {code("stsz"), code("stz2"), code("stts")}) {
            if (const auto* box = find(table, type)) {
                auto c = box->cursor();
                full_box(c);
                if (type != code("stts")) c.u32(); // Sample size, or stz2 field width.
                if (c.u32()) unsupported(box->offset, "samples in the initialization segment");
            }
        }
        const auto* stsd = find(table, code("stsd"));
        if (!stsd) invalid(stbl->offset, "no stsd box");
        auto c = stsd->cursor();
        full_box(c);
        const auto count = c.u32();
        const auto entries = mp4::rest(c);
        if (count != 1 || entries.size() != 1) unsupported(stsd->offset, "multiple mlpa sample descriptions");
        const auto& entry = entries.front();
        auto e = entry.cursor();
        e.skip(6);
        mp4::local_media(info, static_cast<unsigned>(e.uint(2)), entry.offset, "TrueHD");
        e.skip(8 + 2 + 2 + 4);
        // Dolby's mlpa replaces the 16.16 rate with a 32-bit integer.
        const auto sample_rate = e.u32();
        const auto rate = truehd_rate(sample_rate);
        if (!rate) invalid(entry.offset, "unsupported mlpa sample rate");
        const auto children = mp4::rest(e);
        const auto* dmlp = find(children, code("dmlp"));
        if (!dmlp) invalid(entry.offset, "missing dmlp");
        auto d = dmlp->cursor();
        if ((d.u32() >> 28) != rate->code) invalid(dmlp->offset, "dmlp format_info disagrees with the mlpa sample rate");
        out.format.sample_rate = static_cast<unsigned>(sample_rate);
        out.format.frames_per_au = rate->frames;
        out.rate_code = rate->code;
        if (!out.trex.contains(out.format.track_id)) invalid(extends->offset, "missing trex for the mlpa track");
        if (std::uint64_t{out.format.timescale} * rate->frames < out.format.sample_rate)
            unsupported(mdhd->offset, "media clock is too coarse for one AU");
        return out;
    });
}

void check_index(Index& index, const Fragment& fragment, std::uint64_t duration) {
    if (index.references.empty()) return;
    auto& [size, span] = index.references.front();
    if (fragment.offset != index.next_byte || fragment.size > size || duration > span || fragment.tfdt != index.time)
        invalid(index.offset, "sidx disagrees with the media segment");
    index.next_byte += fragment.size;
    index.time += duration;
    size -= fragment.size;
    span -= duration;
    if (!size) {
        if (span) invalid(index.offset, "sidx disagrees with the media segment");
        index.references.erase(index.references.begin());
    }
}

Parsed read_segment(std::span<const std::uint8_t> bytes, const Track& track) {
    return guarded([&] {
        Parsed out;
        const auto top = mp4::children(bytes, 0);
        std::optional<Index> index;
        for (std::size_t i = 0; i < top.size(); ++i) {
            const auto& box = top[i];
            if (box.type == code("styp")) {
                if (i || box.body.size() < 8 || box.body.size() % 4) invalid(box.offset, "invalid styp");
                continue;
            }
            if (box.type == code("emsg") || box.type == code("prft") || box.type == code("free") ||
                box.type == code("skip") || box.type == code("ssix"))
                continue;
            if (box.type == code("sidx")) {
                auto c = box.cursor();
                const auto version = full_box(c).version;
                const unsigned width = version ? 8 : 4;
                const auto id = c.u32();
                const auto scale = c.u32();
                const auto earliest = c.uint(width);
                const auto first = c.uint(width);
                c.skip(2);
                const auto count = c.uint(2);
                if (version > 1 || !count || c.remaining() != count * 12) invalid(box.offset, "invalid sidx");
                if (id != track.format.track_id) continue;
                if (index && !index->references.empty()) invalid(box.offset, "sidx before its previous references end");
                if (scale != track.format.timescale) invalid(box.offset, "sidx timescale differs from the track");
                Index next{box.offset, box.body_offset + box.body.size() + first, earliest, {}};
                for (std::uint64_t r = 0; r < count; ++r) {
                    const auto size = c.u32();
                    const auto duration = c.u32();
                    c.u32(); // SAP fields
                    if (size >> 31) unsupported(box.offset, "hierarchical sidx");
                    if (!size) invalid(box.offset, "empty sidx reference");
                    next.references.emplace_back(size, duration);
                }
                index = std::move(next);
                continue;
            }
            if (box.type == code("mdat")) invalid(box.offset, "mdat without a preceding moof");
            if (box.type != code("moof")) unsupported(box.offset, "box " + mp4::fourcc(box.type) + " in a media segment");
            if (i + 1 == top.size() || top[i + 1].type != code("mdat")) invalid(box.offset, "moof without a following mdat");
            const auto& mdat = top[++i];
            const auto boxes = mp4::children(box.body, box.body_offset);
            const auto* mfhd = find(boxes, code("mfhd"));
            if (!mfhd) invalid(box.offset, "moof without mfhd");
            auto h = mfhd->cursor();
            if (full_box(h).version || h.remaining() != 4) invalid(mfhd->offset, "invalid mfhd");
            Fragment fragment{box.offset, mdat.body_offset + mdat.body.size() - box.offset, 0, h.u32(), 0,
                              out.units.size(), 0};
            fragment.hash = fnv(bytes.subspan(box.offset, fragment.size));
            std::uint64_t previous_end = box.offset;
            std::set<std::uint32_t> seen;
            bool selected_found = false;
            std::uint64_t duration_sum = 0;
            for (const auto& traf : boxes) {
                if (traf.type != code("traf")) continue;
                const auto parts = mp4::children(traf.body, traf.body_offset);
                const auto* tfhd = find(parts, code("tfhd"));
                if (!tfhd) invalid(traf.offset, "traf without tfhd");
                auto t = tfhd->cursor();
                const auto flags = full_box(t).flags;
                const auto id = t.u32();
                if (flags & ~0x3003bu) invalid(tfhd->offset, "unknown tfhd flags");
                if (flags & 0x1) unsupported(tfhd->offset, "explicit base data offset in a fed segment");
                const auto defaults = track.trex.find(id);
                if (defaults == track.trex.end()) invalid(tfhd->offset, "fragment of a track without trex");
                if (!seen.insert(id).second) invalid(traf.offset, "duplicate track in MP4 fragment");
                Defaults d = defaults->second;
                if (flags & 0x2) d.description = t.u32();
                if (flags & 0x8) d.duration = t.u32();
                if (flags & 0x10) d.size = t.u32();
                if (flags & 0x20) t.u32();
                const bool selected = id == track.format.track_id;
                const auto base = flags & 0x20000 ? box.offset : previous_end;
                if (selected) {
                    selected_found = true;
                    if (flags & 0x10000) unsupported(tfhd->offset, "empty track fragment duration");
                    if (d.description != 1) invalid(tfhd->offset, "sample description index without a sample entry");
                    const auto* tfdt = find(parts, code("tfdt"));
                    if (!tfdt) invalid(traf.offset, "track fragment without tfdt");
                    auto c = tfdt->cursor();
                    fragment.tfdt = full_box(c).version == 1 ? c.u64() : c.u32();
                }
                std::uint64_t position = base;
                for (const auto& run : parts) {
                    if (run.type != code("trun")) continue;
                    auto r = run.cursor();
                    const auto fields = full_box(r).flags;
                    const auto count = r.u32();
                    if (fields & ~0xf05u) invalid(run.offset, "unknown trun flags");
                    if (fields & 0x1) {
                        const auto delta = static_cast<std::int32_t>(r.u32());
                        if (delta < 0 && std::uint64_t(-std::int64_t(delta)) > base) invalid(run.offset, "data offset");
                        position = base + static_cast<std::uint64_t>(std::int64_t(delta));
                    }
                    if (fields & 0x4) r.u32();
                    const unsigned per_sample = 4 * unsigned(!!(fields & 0x100) + !!(fields & 0x200) +
                                                             !!(fields & 0x400) + !!(fields & 0x800));
                    if (r.remaining() != std::uint64_t{count} * per_sample) invalid(run.offset, "trun sample count");
                    for (std::uint32_t s = 0; s < count; ++s) {
                        const auto duration = fields & 0x100 ? r.u32() : d.duration;
                        const auto size = fields & 0x200 ? r.u32() : d.size;
                        if (fields & 0x400) r.u32();
                        const auto composition = fields & 0x800 ? r.u32() : 0;
                        if (selected) {
                            if (composition) invalid(run.offset, "composition offset on a TrueHD sample");
                            if (!duration) invalid(run.offset, "zero TrueHD sample duration");
                            const auto end = mdat.body_offset + mdat.body.size();
                            if (!size || position < mdat.body_offset || position >= end || size > end - position)
                                invalid(run.offset, "TrueHD sample outside its mdat");
                            if (!out.units.empty() && out.units.size() > fragment.first) {
                                const auto& last = out.units.back();
                                if (position < last.offset + last.size)
                                    invalid(run.offset, "TrueHD samples overlap or run backwards");
                            }
                            const auto au = bytes.subspan(position, size);
                            if (size < 8 || 2u * ((unsigned(au[0]) << 8 | au[1]) & 0xfffu) != size)
                                invalid(position, "expected one complete TrueHD AU per sample");
                            const bool major = au[4] == 0xf8 && au[5] == 0x72 && au[6] == 0x6f && au[7] == 0xba;
                            if (major && (size == 8 || (au[8] >> 4) != track.rate_code))
                                invalid(position, "TrueHD major sync disagrees with the track sample rate");
                            if (duration > UINT64_MAX - (fragment.tfdt + duration_sum))
                                invalid(run.offset, "decode time overflow");
                            out.units.push_back({position, fragment.tfdt + duration_sum, size, duration, major});
                            duration_sum += duration;
                        }
                        if (size > UINT64_MAX - position) invalid(run.offset, "data offset");
                        position += size;
                    }
                }
                previous_end = position;
            }
            if (!selected_found) invalid(box.offset, "media fragment without the mlpa track");
            fragment.count = out.units.size() - fragment.first;
            if (!fragment.count) invalid(box.offset, "media fragment without TrueHD samples");
            if (index) check_index(*index, fragment, duration_sum);
            out.fragments.push_back(fragment);
        }
        if (index && !index->references.empty()) invalid(index->offset, "sidx references past the segment");
        if (out.fragments.empty()) invalid(0, "media segment without fragments");
        return out;
    });
}

} // namespace

struct TruehdSegmentFeed::State {
    enum class Phase { needed, requested, received, current };
    struct Segment {
        std::uint64_t serial{}, number{};
        bool discontinuity{};
        Phase phase{Phase::needed};
        std::uint64_t ticket{};
        unsigned failures{};
        std::vector<std::uint8_t> bytes;
        std::uint64_t hash{};
        Parsed parsed;
        // Output order after duplicate fragments are skipped.
        std::vector<std::pair<std::size_t, bool>> order; // unit index, stretch start
        std::size_t next{};
    };
    struct Seen {
        std::uint64_t sequence, tfdt, size, hash;
    };
    struct Timeline {
        bool started{};
        std::uint64_t stretch{}, expected{}, sequence{};
        std::int64_t phase{};
        std::deque<Seen> recent;
    };

    Limits limits;
    std::optional<Track> track;
    std::optional<TruehdTrackFormat> format;
    std::deque<Segment> queue;
    std::map<std::uint64_t, std::uint64_t> tickets; // ticket -> segment serial
    struct Done {
        std::uint64_t number, size, hash;
    };
    std::map<std::uint64_t, Done> history; // segment serial
    std::deque<std::uint64_t> history_order;
    std::uint64_t next_serial{1}, next_ticket{1}, duplicates{};
    std::optional<TruehdFeedResult> error;
    std::optional<std::uint64_t> error_serial;
    Timeline timeline;
    bool ended{};

    Segment* by_serial(std::uint64_t serial) {
        const auto it = std::ranges::find(queue, serial, &Segment::serial);
        return it == queue.end() ? nullptr : &*it;
    }

    void remember(const Segment& segment) {
        history[segment.serial] = {segment.number, segment.bytes.size(), segment.hash};
        history_order.push_back(segment.serial);
        while (history_order.size() > 4 * std::size_t{limits.window} + 16) {
            history.erase(history_order.front());
            history_order.pop_front();
        }
        std::erase_if(tickets, [&](const auto& entry) {
            return !history.contains(entry.second) && !by_serial(entry.second);
        });
    }

    TruehdFeedResult attempt_failed(Segment& segment, TruehdFeedResult result) {
        ++segment.failures;
        segment.phase = Phase::needed;
        segment.ticket = 0;
        result.segment = segment.number;
        result.attempts_left = segment.failures >= limits.max_attempts ? 0 : limits.max_attempts - segment.failures;
        if (!result.attempts_left) {
            if (result.status == TruehdFeedStatus::ok) result.status = TruehdFeedStatus::fetch_failed;
            error = result;
            error_serial = segment.serial;
        }
        return result;
    }

    // Check one received segment against the stream so far. Commit only on success.
    std::optional<TruehdFeedResult> admit(Segment& segment) {
        auto next = timeline;
        const auto& format_ = *format;
        const auto rate = static_cast<std::int64_t>(format_.sample_rate);
        const auto scale = static_cast<std::int64_t>(format_.timescale) * format_.frames_per_au;
        std::vector<std::pair<std::size_t, bool>> order;
        std::uint64_t skipped = 0;
        const auto fault = [&](std::uint64_t offset, std::string message) {
            return TruehdFeedResult{TruehdFeedStatus::invalid_data, segment.number, offset, 0, std::move(message)};
        };
        for (std::size_t f = 0; f < segment.parsed.fragments.size(); ++f) {
            const auto& fragment = segment.parsed.fragments[f];
            const bool start = !next.started || (f == 0 && segment.discontinuity);
            if (start) {
                if (!segment.parsed.units[fragment.first].major)
                    return fault(segment.parsed.units[fragment.first].offset,
                                 "a stretch must begin at a TrueHD major sync");
                if (next.started) ++next.stretch;
                next.started = true;
                next.expected = fragment.tfdt;
                next.phase = 0;
                next.recent.clear();
            } else {
                if (fragment.sequence <= next.sequence) {
                    const auto same = std::ranges::find_if(next.recent, [&](const Seen& seen) {
                        return seen.sequence == fragment.sequence && seen.tfdt == fragment.tfdt &&
                               seen.size == fragment.size && seen.hash == fragment.hash;
                    });
                    if (same == next.recent.end())
                        return fault(fragment.offset, "mfhd sequence number " + std::to_string(fragment.sequence) +
                                                          " does not follow " + std::to_string(next.sequence));
                    ++skipped;
                    continue;
                }
                if (fragment.tfdt != next.expected)
                    return fault(fragment.offset, std::string(fragment.tfdt < next.expected ? "overlap" : "gap") +
                                                      " in the timeline without a declared discontinuity: tfdt " +
                                                      std::to_string(fragment.tfdt) + ", expected " +
                                                      std::to_string(next.expected));
            }
            next.sequence = fragment.sequence;
            for (std::size_t u = 0; u < fragment.count; ++u) {
                const auto& unit = segment.parsed.units[fragment.first + u];
                // Keep the fractional phase across samples, fragments and segments.
                const auto step = static_cast<std::int64_t>(unit.duration) * rate - scale;
                next.phase += step;
                if (step <= -rate || step >= rate || next.phase <= -rate || next.phase >= rate)
                    return fault(unit.offset, "TrueHD sample durations disagree with the AU clock");
                next.expected += unit.duration;
                order.emplace_back(fragment.first + u, start && u == 0);
            }
            next.recent.push_back({fragment.sequence, fragment.tfdt, fragment.size, fragment.hash});
            if (next.recent.size() > 64) next.recent.pop_front();
        }
        timeline = std::move(next);
        duplicates += skipped;
        segment.order = std::move(order);
        segment.next = 0;
        return {};
    }
};

TruehdSegmentFeed::TruehdSegmentFeed() : TruehdSegmentFeed(Limits{}) {}
TruehdSegmentFeed::TruehdSegmentFeed(Limits limits) : state_(std::make_unique<State>()) {
    if (!limits.window) limits.window = 1;
    if (!limits.max_attempts) limits.max_attempts = 1;
    state_->limits = limits;
}
TruehdSegmentFeed::TruehdSegmentFeed(TruehdSegmentFeed&&) noexcept = default;
TruehdSegmentFeed& TruehdSegmentFeed::operator=(TruehdSegmentFeed&&) noexcept = default;
TruehdSegmentFeed::~TruehdSegmentFeed() = default;

TruehdFeedResult TruehdSegmentFeed::initialize(std::span<const std::uint8_t> init, std::uint32_t track_id) {
    auto& s = *state_;
    const auto limits = s.limits;
    s = State{};
    s.limits = limits;
    try {
        s.track = read_init(init, track_id);
    } catch (const Problem& problem) {
        return {problem.status, 0, problem.offset, 0, problem.message};
    }
    s.format = s.track->format;
    return {};
}

const std::optional<TruehdTrackFormat>& TruehdSegmentFeed::format() const noexcept { return state_->format; }

TruehdFeedResult TruehdSegmentFeed::schedule(std::uint64_t segment, bool discontinuity) {
    auto& s = *state_;
    if (!s.format) return {TruehdFeedStatus::invalid_call, segment, 0, 0, "initialize first"};
    if (s.ended) return {TruehdFeedStatus::invalid_call, segment, 0, 0, "the stream has ended"};
    if (std::ranges::find(s.queue, segment, &State::Segment::number) != s.queue.end())
        return {TruehdFeedStatus::invalid_call, segment, 0, 0, "segment number already scheduled"};
    auto& added = s.queue.emplace_back();
    added.serial = s.next_serial++;
    added.number = segment;
    added.discontinuity = discontinuity;
    return accepted(segment);
}

void TruehdSegmentFeed::end_of_stream() noexcept { state_->ended = true; }

std::optional<TruehdSegmentRequest> TruehdSegmentFeed::next_request() {
    auto& s = *state_;
    if (s.error) return {};
    const auto window = std::min<std::size_t>(s.limits.window, s.queue.size());
    for (std::size_t i = 0; i < window; ++i) {
        auto& segment = s.queue[i];
        if (segment.phase != State::Phase::needed) continue;
        segment.phase = State::Phase::requested;
        segment.ticket = s.next_ticket++;
        s.tickets[segment.ticket] = segment.serial;
        return TruehdSegmentRequest{segment.ticket, segment.number, segment.failures + 1};
    }
    return {};
}

TruehdFeedResult TruehdSegmentFeed::deliver(std::uint64_t ticket, std::span<const std::uint8_t> bytes) {
    auto& s = *state_;
    const auto found = s.tickets.find(ticket);
    if (found == s.tickets.end()) return {TruehdFeedStatus::stale, 0, 0, 0, "unknown ticket"};
    auto* segment = s.by_serial(found->second);
    const auto compare = [&](std::uint64_t number, std::uint64_t size, std::uint64_t hash) -> TruehdFeedResult {
        if (size == bytes.size() && hash == fnv(bytes))
            return {TruehdFeedStatus::duplicate, number, 0, 0, "segment already received"};
        return {TruehdFeedStatus::invalid_data, number, 0, 0, "a second copy of the segment has different bytes"};
    };
    if (!segment) {
        const auto old = s.history.find(found->second);
        if (old == s.history.end()) return {TruehdFeedStatus::stale, 0, 0, 0, "dropped segment"};
        return compare(old->second.number, old->second.size, old->second.hash);
    }
    if (segment->phase == State::Phase::received || segment->phase == State::Phase::current)
        return compare(segment->number, segment->bytes.size(), segment->hash);
    if (segment->phase != State::Phase::requested || segment->ticket != ticket)
        return {TruehdFeedStatus::stale, segment->number, 0, 0, "superseded ticket"};
    if (bytes.size() > s.limits.max_segment_bytes)
        return s.attempt_failed(*segment, {TruehdFeedStatus::unsupported, 0, 0, 0, "segment larger than the limit"});
    try {
        segment->parsed = read_segment(bytes, *s.track);
    } catch (const Problem& problem) {
        return s.attempt_failed(*segment, {problem.status, 0, problem.offset, 0, problem.message});
    }
    segment->bytes.assign(bytes.begin(), bytes.end());
    segment->hash = fnv(bytes);
    segment->phase = State::Phase::received;
    return accepted(segment->number);
}

TruehdFeedResult TruehdSegmentFeed::fail(std::uint64_t ticket) {
    auto& s = *state_;
    const auto found = s.tickets.find(ticket);
    auto* segment = found == s.tickets.end() ? nullptr : s.by_serial(found->second);
    if (!segment || segment->phase != State::Phase::requested || segment->ticket != ticket)
        return {TruehdFeedStatus::stale, segment ? segment->number : 0, 0, 0, "no fetch for this ticket"};
    return s.attempt_failed(*segment, {TruehdFeedStatus::ok, 0, 0, 0, "fetch failed"});
}

TruehdFeedResult TruehdSegmentFeed::cancel(std::uint64_t ticket) {
    auto& s = *state_;
    const auto found = s.tickets.find(ticket);
    auto* segment = found == s.tickets.end() ? nullptr : s.by_serial(found->second);
    if (!segment || segment->phase != State::Phase::requested || segment->ticket != ticket)
        return {TruehdFeedStatus::stale, segment ? segment->number : 0, 0, 0, "no fetch for this ticket"};
    segment->phase = State::Phase::needed;
    segment->ticket = 0;
    return accepted(segment->number);
}

TruehdFeedResult TruehdSegmentFeed::drop_from(std::uint64_t number) {
    auto& s = *state_;
    const auto it = std::ranges::find(s.queue, number, &State::Segment::number);
    if (it == s.queue.end()) return {TruehdFeedStatus::invalid_call, number, 0, 0, "segment not scheduled"};
    if (it->phase == State::Phase::current && it->next)
        return {TruehdFeedStatus::invalid_call, number, 0, 0, "the segment is already being returned"};
    if (s.error_serial)
        for (auto drop = it; drop != s.queue.end(); ++drop)
            if (drop->serial == *s.error_serial) {
                s.error.reset();
                s.error_serial.reset();
            }
    s.queue.erase(it, s.queue.end());
    s.ended = false;
    return accepted(number);
}

std::optional<TruehdFeedUnit> TruehdSegmentFeed::next_unit() {
    auto& s = *state_;
    while (!s.error && !s.queue.empty()) {
        auto& segment = s.queue.front();
        if (segment.phase == State::Phase::received) {
            if (auto problem = s.admit(segment)) {
                s.error = std::move(problem);
                s.error_serial = segment.serial;
                return {};
            }
            segment.phase = State::Phase::current;
        }
        if (segment.phase != State::Phase::current) return {};
        if (segment.next == segment.order.size()) {
            s.remember(segment);
            s.queue.pop_front();
            continue;
        }
        const auto [index, start] = segment.order[segment.next++];
        const auto& unit = segment.parsed.units[index];
        TruehdFeedUnit out;
        out.bytes = std::span<const std::uint8_t>(segment.bytes).subspan(unit.offset, unit.size);
        out.segment = segment.number;
        out.segment_offset = unit.offset;
        out.decode_time = unit.decode_time;
        out.duration = unit.duration;
        out.stretch = s.timeline.stretch;
        out.stretch_start = start;
        out.major_sync = unit.major;
        return out;
    }
    return {};
}

const std::optional<TruehdFeedResult>& TruehdSegmentFeed::error() const noexcept { return state_->error; }

bool TruehdSegmentFeed::finished() const noexcept {
    const auto& s = *state_;
    if (!s.ended || s.error) return false;
    return s.queue.empty() ||
           (s.queue.size() == 1 && s.queue.front().phase == State::Phase::current &&
            s.queue.front().next == s.queue.front().order.size());
}

std::uint64_t TruehdSegmentFeed::duplicate_fragments() const noexcept { return state_->duplicates; }

} // namespace ooa
