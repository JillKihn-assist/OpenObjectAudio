// SPDX-License-Identifier: Apache-2.0
#include <ooa/iamf_mp4.hpp>

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace ooa {
namespace {
constexpr std::uint32_t code(const char (&s)[5]) {
    return std::uint32_t(std::uint8_t(s[0])) << 24 | std::uint32_t(std::uint8_t(s[1])) << 16 |
           std::uint32_t(std::uint8_t(s[2])) << 8 | std::uint32_t(std::uint8_t(s[3]));
}

struct Failure {
    IamfMp4Status status;
    std::uint64_t offset;
    std::string message;
};
[[noreturn]] void fail(IamfMp4Status status, std::uint64_t offset, std::string message) {
    throw Failure{status, offset, std::move(message)};
}
[[noreturn]] void invalid(std::uint64_t offset, std::string message) {
    fail(IamfMp4Status::invalid_data, offset, std::move(message));
}

// Big-endian fields of one box body; `base` is the body's file offset.
class Cursor {
public:
    Cursor(std::span<const std::uint8_t> bytes, std::uint64_t base) : bytes_(bytes), base_(base) {}
    std::uint64_t uint(unsigned n) {
        need(n);
        std::uint64_t value = 0;
        for (unsigned i = 0; i < n; ++i) value = value << 8 | bytes_[at_ + i];
        at_ += n;
        return value;
    }
    std::uint32_t u32() { return static_cast<std::uint32_t>(uint(4)); }
    std::uint64_t u64() { return uint(8); }
    std::int16_t s16() { return static_cast<std::int16_t>(static_cast<std::uint16_t>(uint(2))); }
    void skip(std::size_t n) {
        need(n);
        at_ += n;
    }
    std::span<const std::uint8_t> take(std::size_t n) {
        need(n);
        const auto out = bytes_.subspan(at_, n);
        at_ += n;
        return out;
    }
    std::uint64_t leb128() {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i) {
            const auto byte = static_cast<std::uint8_t>(uint(1));
            value |= std::uint64_t(byte & 0x7f) << (7 * i);
            if (!(byte & 0x80)) return value;
        }
        invalid(offset(), "leb128 longer than 8 bytes");
    }
    std::size_t remaining() const noexcept { return bytes_.size() - at_; }
    std::uint64_t offset() const noexcept { return base_ + at_; }

private:
    void need(std::size_t n) const {
        if (n > bytes_.size() - at_) invalid(offset(), "box field past the end of its box");
    }
    std::span<const std::uint8_t> bytes_;
    std::uint64_t base_;
    std::size_t at_{};
};

struct Box {
    std::uint32_t type{};
    std::span<const std::uint8_t> body;
    std::uint64_t offset{};      // Of the box header.
    std::uint64_t body_offset{}; // Of the body.
    Cursor cursor() const { return {body, body_offset}; }
};

std::vector<Box> children(std::span<const std::uint8_t> data, std::uint64_t offset) {
    std::vector<Box> out;
    std::size_t at = 0;
    while (at < data.size()) {
        Cursor c(data.subspan(at), offset + at);
        if (c.remaining() < 8) invalid(offset + at, "truncated box header");
        std::uint64_t size = c.u32();
        const auto type = c.u32();
        std::size_t header = 8;
        if (size == 1) {
            if (c.remaining() < 8) invalid(offset + at, "truncated box header");
            size = c.u64();
            header = 16;
        } else if (size == 0) {
            size = data.size() - at;
        }
        if (size < header || size > data.size() - at) invalid(offset + at, "box size exceeds its container");
        out.push_back({type, data.subspan(at + header, static_cast<std::size_t>(size) - header), offset + at,
                       offset + at + header});
        at += static_cast<std::size_t>(size);
    }
    return out;
}

const Box* find(const std::vector<Box>& boxes, std::uint32_t type) {
    const auto it = std::ranges::find(boxes, type, &Box::type);
    return it == boxes.end() ? nullptr : &*it;
}

struct FullBox {
    unsigned version;
    std::uint32_t flags;
};
FullBox full_box(Cursor& c) {
    const auto word = c.u32();
    return {word >> 24, word & 0xffffff};
}

// The child boxes in the rest of a body.
std::vector<Box> rest(Cursor& c) {
    const auto offset = c.offset();
    return children(c.take(c.remaining()), offset);
}

struct Defaults {
    std::uint32_t description{1}, duration{}, size{};
};

std::string fourcc(std::uint32_t value) {
    std::string out(4, ' ');
    for (int i = 0; i < 4; ++i) out[std::size_t(i)] = static_cast<char>(value >> (24 - 8 * i));
    return out;
}

// The entries of a 'roll' sample group description (ISO/IEC 14496-12 8.9.3).
struct Roll {
    std::vector<std::int16_t> distances; // By group_description_index - 1.
    std::uint32_t default_index{};       // Version 2: the entry of the samples no 'sbgp' maps.
};

std::optional<Roll> roll_descriptions(const std::vector<Box>& boxes) {
    std::optional<Roll> out;
    for (const auto& box : boxes) {
        if (box.type != code("sgpd")) continue;
        auto c = box.cursor();
        const auto version = full_box(c).version;
        if (c.u32() != code("roll")) continue;
        if (out) invalid(box.offset, "two 'roll' sample group descriptions");
        Roll roll;
        std::uint32_t length = 2;
        if (version >= 1) length = c.u32();
        if (version >= 2) roll.default_index = c.u32();
        const auto count = c.u32();
        if (count > c.remaining() / 2) invalid(box.offset, "sgpd entry count");
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto size = version >= 1 && length == 0 ? c.u32() : length;
            if (size < 2) invalid(box.offset, "roll entry shorter than its distance");
            const auto at = c.offset();
            auto entry = Cursor(c.take(size), at);
            roll.distances.push_back(entry.s16());
        }
        out = std::move(roll);
    }
    return out;
}

// The runs of a 'roll' sample-to-group box (8.9.2): sample counts and group indices.
struct RollMap {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> runs;
    std::uint64_t offset{};
};

std::optional<RollMap> roll_mapping(const std::vector<Box>& boxes) {
    std::optional<RollMap> out;
    for (const auto& box : boxes) {
        if (box.type != code("sbgp")) continue;
        auto c = box.cursor();
        const auto version = full_box(c).version;
        if (c.u32() != code("roll")) continue;
        if (out) invalid(box.offset, "two 'roll' sample-to-group boxes");
        if (version == 1) c.u32(); // grouping_type_parameter
        const auto count = c.u32();
        if (count > c.remaining() / 8) invalid(box.offset, "sbgp entry count");
        RollMap map{{}, box.offset};
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto samples = c.u32();
            map.runs.emplace_back(samples, c.u32());
        }
        out = std::move(map);
    }
    return out;
}

// The 'roll' groups of one track's samples so far: as 'sbgp' boxes and
// defaults associate them, and as they would be if the single description in
// each scope ('traf', else 'stbl') stood for its samples, which writers that
// never map them (libiamf's conformance files) intend.
struct TrackRoll {
    std::optional<Roll> movie; // The descriptions in 'stbl'.
    std::set<std::int16_t> distances, implied_distances;
    std::uint64_t members{}, implied_members{};
    bool mapped{};            // An 'sbgp' or a default entry appeared.
    std::uint64_t conflict{}, implied_conflict{}; // Where a second distance appears.

    // Gives the next `count` samples their groups: the runs in order, then the
    // default entry for the samples the runs leave. In a track fragment an index
    // above 0x10000 names the fragment's own description (8.9.4).
    void associate(std::uint64_t count, const std::optional<RollMap>& map, const std::optional<Roll>& local,
                   std::uint32_t default_index, std::uint64_t where) {
        auto member = [&](std::uint32_t index, std::uint64_t n, std::uint64_t at) {
            if (!index || !n) return;
            const Roll* table = movie ? &*movie : nullptr;
            if (index > 0x10000) {
                table = local ? &*local : nullptr;
                index -= 0x10000;
            }
            if (!table || index > table->distances.size()) invalid(at, "a 'roll' group index without a description");
            if (distances.insert(table->distances[index - 1]).second && distances.size() == 2) conflict = at;
            members += n;
        };
        std::uint64_t covered = 0;
        if (map) {
            for (const auto& [samples, index] : map->runs) {
                const auto n = std::min<std::uint64_t>(samples, count - covered);
                member(index, n, map->offset);
                covered += n;
            }
        }
        member(default_index, count - covered, where);
        mapped |= map || default_index;
        const Roll* scope = local ? &*local : movie ? &*movie : nullptr;
        if (!map && !default_index && count && scope && scope->distances.size() == 1) {
            if (implied_distances.insert(scope->distances.front()).second && implied_distances.size() == 2)
                implied_conflict = where;
            implied_members += count;
        }
    }
};

struct Parser {
    std::uint64_t file_size;
    const IamfMp4Limits& limits;
    IamfMp4File& file;
    std::map<std::uint32_t, Defaults> trex;           // track_ID -> movie fragment defaults
    std::map<std::uint32_t, std::size_t> iamf_tracks; // track_ID -> index in file.tracks
    std::map<std::uint32_t, std::uint64_t> next_time; // track_ID -> end of its samples so far
    std::map<std::uint32_t, TrackRoll> rolls;         // track_ID -> 'roll' groups of its samples
    std::set<std::uint32_t> dropped;                  // track_ID of IAMF tracks a fragment made unreadable
    std::map<std::uint32_t, std::uint32_t> entry_counts; // track_ID -> sample entries of an IAMF track

    // An IAMF track whose fragment breaks a limit or a rule of its own is
    // dropped with the reason in its summary; the other tracks stay readable.
    void drop(std::uint32_t id, const Failure& failure) {
        for (auto& summary : file.all_tracks) {
            if (!summary.iamf || summary.track_id != id || summary.status != IamfMp4Status::ok) continue;
            summary.status = failure.status;
            summary.error_offset = failure.offset;
            summary.message = failure.message;
        }
        dropped.insert(id);
    }
    void remove_dropped() {
        std::erase_if(file.tracks, [&](const IamfMp4Track& t) { return dropped.contains(t.track_id); });
    }

    void check_payload(std::uint64_t offset, std::uint64_t size, std::uint64_t where) const {
        if (offset > file_size || size > file_size - offset) invalid(where, "sample data past the end of the file");
    }
    void add_sample(IamfMp4Track& track, IamfMp4Sample sample, std::uint64_t where) {
        if (track.samples.size() >= limits.max_samples) fail(IamfMp4Status::unsupported, where, "too many samples");
        check_payload(sample.offset, sample.size, where);
        track.samples.push_back(sample);
    }

    void movie(const Box& moov) {
        const auto boxes = children(moov.body, moov.body_offset);
        const auto* mvhd = find(boxes, code("mvhd"));
        if (!mvhd) invalid(moov.offset, "no mvhd box");
        auto c = mvhd->cursor();
        c.skip(full_box(c).version == 1 ? 16 : 8);
        file.movie_timescale = c.u32();
        if (const auto* mvex = find(boxes, code("mvex"))) {
            for (const auto& box : children(mvex->body, mvex->body_offset)) {
                if (box.type != code("trex")) continue;
                auto t = box.cursor();
                full_box(t);
                const auto id = t.u32();
                Defaults d;
                d.description = t.u32();
                d.duration = t.u32();
                d.size = t.u32();
                trex[id] = d;
            }
        }
        for (const auto& box : boxes) {
            if (box.type != code("trak")) continue;
            const auto index = file.track_count++;
            track(box, index);
        }
    }

    void track(const Box& trak, std::uint32_t index) {
        auto& summary = file.all_tracks.emplace_back();
        summary.index = index;
        const auto boxes = children(trak.body, trak.body_offset);
        const auto* tkhd = find(boxes, code("tkhd"));
        if (tkhd) {
            auto t = tkhd->cursor();
            t.skip(full_box(t).version == 1 ? 16 : 8);
            summary.track_id = t.u32();
        }
        const auto* mdia = find(boxes, code("mdia"));
        if (!mdia) return;
        const auto media = children(mdia->body, mdia->body_offset);
        if (const auto* hdlr = find(media, code("hdlr"))) {
            auto h = hdlr->cursor();
            full_box(h);
            h.u32(); // pre_defined
            summary.handler = fourcc(h.u32());
        }
        const auto* minf = find(media, code("minf"));
        if (!minf) return;
        const auto info = children(minf->body, minf->body_offset);
        const auto* stbl = find(info, code("stbl"));
        if (!stbl) return;
        const auto table = children(stbl->body, stbl->body_offset);
        const auto* stsd = find(table, code("stsd"));
        if (!stsd) return;
        auto c = stsd->cursor();
        full_box(c);
        const auto entry_count = c.u32();
        const auto entries = rest(c);
        for (const auto& entry : entries) summary.sample_entries.push_back(fourcc(entry.type));
        summary.iamf = std::ranges::any_of(entries, [](const Box& b) { return b.type == code("iamf"); });
        if (!summary.iamf) return;
        file.iamf_entry_seen = true;
        try {
            if (entry_count != entries.size()) invalid(stsd->offset, "stsd entry count differs from its entries");
            if (!std::ranges::all_of(entries, [](const Box& b) { return b.type == code("iamf"); }))
                fail(IamfMp4Status::unsupported, stsd->offset, "an IAMF track with sample entries of another type");
            if (!tkhd) invalid(trak.offset, "no tkhd box");
            iamf_track(summary.track_id, index, media, *mdia, *stbl, table, entries, boxes);
        } catch (const Failure& failure) {
            // The other tracks stay readable.
            summary.status = failure.status;
            summary.error_offset = failure.offset;
            summary.message = failure.message;
        }
    }

    void iamf_track(std::uint32_t id, std::uint32_t index, const std::vector<Box>& media, const Box& mdia,
                    const Box& stbl, const std::vector<Box>& table, const std::vector<Box>& entries,
                    const std::vector<Box>& trak) {
        IamfMp4Track out;
        out.index = index;
        out.track_id = id;
        const auto* mdhd = find(media, code("mdhd"));
        if (!mdhd) invalid(mdia.offset, "no mdhd box");
        auto m = mdhd->cursor();
        m.skip(full_box(m).version == 1 ? 16 : 8);
        out.timescale = m.u32();
        if (!out.timescale) invalid(mdhd->offset, "zero media timescale");

        for (const auto& entry : entries) out.entries.push_back(sample_entry(entry));
        out.descriptors = out.entries.front().descriptors;
        out.descriptors_offset = out.entries.front().descriptors_offset;
        entry_counts[out.track_id] = static_cast<std::uint32_t>(out.entries.size());
        edits(trak, out);
        sample_table(table, out);
        auto& roll = rolls[out.track_id];
        roll = {};
        roll.movie = roll_descriptions(table);
        roll.associate(out.samples.size(), roll_mapping(table), std::nullopt,
                       roll.movie ? roll.movie->default_index : 0, stbl.offset);
        next_time[out.track_id] =
            out.samples.empty() ? 0 : out.samples.back().decode_time + out.samples.back().duration;
        iamf_tracks[out.track_id] = file.tracks.size();
        file.tracks.push_back(std::move(out));
    }

    // AudioSampleEntry('iamf') with its IAConfigurationBox (section 6.2.3, 6.2.4).
    static IamfMp4SampleEntry sample_entry(const Box& entry) {
        IamfMp4SampleEntry out;
        auto c = entry.cursor();
        c.skip(6); // SampleEntry reserved
        c.skip(2); // data_reference_index
        const auto version = c.uint(2);
        if (version != 0)
            fail(IamfMp4Status::unsupported, entry.offset, "IAMF sample entry is not a version 0 AudioSampleEntry");
        c.skip(6 + 2 + 2 + 2 + 2 + 4); // reserved, channelcount, samplesize, pre_defined, reserved, samplerate
        const auto boxes = rest(c);
        const auto* iacb = find(boxes, code("iacb"));
        if (!iacb) invalid(entry.offset, "IAMF sample entry without an iacb box");
        auto b = iacb->cursor();
        const auto version_byte = b.uint(1);
        if (version_byte != 1)
            fail(IamfMp4Status::unsupported, iacb->offset,
                 "iacb configurationVersion " + std::to_string(version_byte) + " is not 1");
        const auto size = b.leb128();
        if (size > b.remaining()) invalid(b.offset(), "configOBUs past the end of the iacb box");
        out.descriptors_offset = b.offset();
        const auto obus = b.take(static_cast<std::size_t>(size));
        out.descriptors.assign(obus.begin(), obus.end());
        return out;
    }

    static void edits(const std::vector<Box>& trak, IamfMp4Track& track) {
        const auto* edts = find(trak, code("edts"));
        if (!edts) return;
        const auto boxes = children(edts->body, edts->body_offset);
        const auto* elst = find(boxes, code("elst"));
        if (!elst) return;
        auto c = elst->cursor();
        const auto version = full_box(c).version;
        const auto count = c.u32();
        if (count > c.remaining() / (version == 1 ? 20 : 12)) invalid(elst->offset, "elst entry count");
        for (std::uint32_t i = 0; i < count; ++i) {
            IamfMp4Edit edit;
            if (version == 1) {
                edit.segment_duration = c.u64();
                edit.media_time = static_cast<std::int64_t>(c.u64());
            } else {
                edit.segment_duration = c.u32();
                edit.media_time = static_cast<std::int32_t>(c.u32());
            }
            const auto rate = c.s16();
            c.skip(2); // media_rate_fraction
            if (edit.media_time != -1 && rate != 1)
                fail(IamfMp4Status::unsupported, elst->offset, "an edit with a media rate other than 1");
            track.edits.push_back(edit);
        }
    }

    void sample_table(const std::vector<Box>& table, IamfMp4Track& track) {
        if (const auto* ctts = find(table, code("ctts"))) {
            // Section 6.2.2: CTS equals DTS; ctts is not used.
            auto c = ctts->cursor();
            full_box(c);
            const auto count = c.u32();
            if (count > c.remaining() / 8) invalid(ctts->offset, "ctts entry count");
            for (std::uint32_t i = 0; i < count; ++i) {
                c.u32();
                if (c.u32()) invalid(ctts->offset, "composition offsets in an IAMF track");
            }
        }
        // Sample sizes in 'stsz', or in 'stz2' with 4-, 8- or 16-bit fields (ISO/IEC 14496-12 8.7.3).
        const auto* stz2 = find(table, code("stz2"));
        const auto* stsz = find(table, code("stsz"));
        const auto* stts = find(table, code("stts"));
        const auto* stsc = find(table, code("stsc"));
        const auto* stco = find(table, code("stco"));
        const auto* co64 = find(table, code("co64"));
        if (stsz && stz2) invalid(stz2->offset, "both stsz and stz2");
        if (!stsz) stsz = stz2;
        if (!stsz || !stts || !stsc || (!stco && !co64)) invalid(0, "IAMF track without a complete sample table");

        auto sizes = stsz->cursor();
        full_box(sizes);
        std::uint32_t uniform = 0, field = 32;
        if (stz2) {
            sizes.skip(3); // reserved
            field = static_cast<std::uint32_t>(sizes.uint(1));
            if (field != 4 && field != 8 && field != 16)
                invalid(stz2->offset, "stz2 field size " + std::to_string(field) + " is not 4, 8 or 16");
        } else {
            uniform = sizes.u32();
        }
        const auto count = sizes.u32();
        if (count > limits.max_samples) fail(IamfMp4Status::unsupported, stsz->offset, "too many samples");
        if (!uniform && count > sizes.remaining() * 8 / field)
            invalid(stsz->offset, stz2 ? "stz2 entry count" : "stsz entry count");
        std::uint32_t packed = 0; // The byte of two 4-bit sizes, the second still to come.
        std::uint64_t sized = 0;
        auto next_size = [&]() -> std::uint32_t {
            const auto i = sized++;
            if (uniform) return uniform;
            if (field == 4) {
                if (i % 2 == 0) packed = static_cast<std::uint32_t>(sizes.uint(1));
                return i % 2 == 0 ? packed >> 4 : packed & 0xf;
            }
            return static_cast<std::uint32_t>(sizes.uint(field / 8));
        };

        auto times = stts->cursor();
        full_box(times);
        const auto runs = times.u32();
        if (runs > times.remaining() / 8) invalid(stts->offset, "stts entry count");
        std::vector<std::pair<std::uint32_t, std::uint32_t>> durations;
        std::uint64_t timed = 0;
        for (std::uint32_t i = 0; i < runs; ++i) {
            const auto n = times.u32(), delta = times.u32();
            durations.emplace_back(n, delta);
            timed += n;
        }
        if (timed != count) invalid(stts->offset, "stts and stsz sample counts differ");

        auto chunks_box = stsc->cursor();
        full_box(chunks_box);
        const auto chunk_runs = chunks_box.u32();
        if (chunk_runs > chunks_box.remaining() / 12) invalid(stsc->offset, "stsc entry count");
        struct Run {
            std::uint32_t first, samples, description;
        };
        std::vector<Run> layout;
        for (std::uint32_t i = 0; i < chunk_runs; ++i) {
            const auto first = chunks_box.u32(), samples = chunks_box.u32(), description = chunks_box.u32();
            if (!description || description > track.entries.size())
                invalid(stsc->offset, "sample description index " + std::to_string(description) + " without a sample entry");
            if (!samples || !first || (!layout.empty() && first <= layout.back().first) ||
                (layout.empty() && first != 1))
                invalid(stsc->offset, "stsc runs out of order");
            layout.push_back({first, samples, description});
        }
        auto offsets_box = (co64 ? co64 : stco)->cursor();
        full_box(offsets_box);
        const auto chunk_count = offsets_box.u32();
        if (chunk_count > offsets_box.remaining() / (co64 ? 8 : 4)) invalid(0, "chunk offset count");

        std::size_t run = 0, duration_run = 0;
        std::uint32_t in_duration_run = 0;
        std::uint64_t decode_time = 0, sample = 0;
        for (std::uint32_t chunk = 1; chunk <= chunk_count; ++chunk) {
            while (run + 1 < layout.size() && layout[run + 1].first <= chunk) ++run;
            std::uint64_t offset = co64 ? offsets_box.u64() : offsets_box.u32();
            if (layout.empty()) invalid(stsc->offset, "chunks without stsc runs");
            for (std::uint32_t i = 0; i < layout[run].samples; ++i, ++sample) {
                if (sample >= count) invalid(stsc->offset, "chunks hold more samples than stsz");
                const std::uint32_t size = next_size();
                while (in_duration_run == durations[duration_run].first) {
                    ++duration_run;
                    in_duration_run = 0;
                }
                const auto duration = durations[duration_run].second;
                ++in_duration_run;
                add_sample(track, {offset, size, duration, decode_time, layout[run].description - 1}, stsz->offset);
                if (size > std::numeric_limits<std::uint64_t>::max() - offset) invalid(stsz->offset, "sample offset");
                offset += size;
                decode_time += duration;
            }
        }
        if (sample != count) invalid(stsc->offset, "chunks hold fewer samples than stsz");
    }

    void fragment(const Box& moof) {
        std::uint64_t previous_end = moof.offset; // Data end of the previous track fragment.
        for (const auto& traf : children(moof.body, moof.body_offset)) {
            if (traf.type != code("traf")) continue;
            const auto boxes = children(traf.body, traf.body_offset);
            const auto* tfhd = find(boxes, code("tfhd"));
            if (!tfhd) invalid(traf.offset, "traf without tfhd");
            auto c = tfhd->cursor();
            const auto flags = full_box(c).flags;
            const auto id = c.u32();
            Defaults d = trex.contains(id) ? trex[id] : Defaults{};
            std::uint64_t base = flags & 0x20000 ? moof.offset : previous_end;
            if (flags & 0x1) base = c.u64();
            if (flags & 0x2) d.description = c.u32();
            if (flags & 0x8) d.duration = c.u32();
            if (flags & 0x10) d.size = c.u32();
            if (flags & 0x20) c.u32();
            const auto it = iamf_tracks.find(id);
            IamfMp4Track* track =
                it == iamf_tracks.end() || dropped.contains(id) ? nullptr : &file.tracks[it->second];
            // A failure of the IAMF track's own samples drops that track; the fields
            // are still read to place the data of the track fragments that follow.
            const auto own = [&](auto&& step) {
                if (!track) return;
                try {
                    step();
                } catch (const Failure& failure) {
                    drop(id, failure);
                    track = nullptr;
                }
            };
            own([&] {
                if (!d.description || d.description > entry_counts[id])
                    invalid(tfhd->offset,
                            "sample description index " + std::to_string(d.description) + " without a sample entry");
            });
            std::uint64_t decode_time = next_time[id];
            if (const auto* tfdt = find(boxes, code("tfdt"))) {
                auto t = tfdt->cursor();
                decode_time = full_box(t).version == 1 ? t.u64() : t.u32();
            }
            std::uint64_t position = base;
            const std::size_t first_sample = track ? track->samples.size() : 0;
            for (const auto& box : boxes) {
                if (box.type != code("trun")) continue;
                auto r = box.cursor();
                const auto trun_flags = full_box(r).flags;
                const auto count = r.u32();
                if (trun_flags & 0x1) {
                    const auto delta = static_cast<std::int32_t>(r.u32());
                    if (delta < 0 && std::uint64_t(-std::int64_t(delta)) > base) invalid(box.offset, "data offset");
                    position = base + delta;
                }
                if (trun_flags & 0x4) r.u32();
                const unsigned per_sample = 4 * (!!(trun_flags & 0x100) + !!(trun_flags & 0x200) +
                                                 !!(trun_flags & 0x400) + !!(trun_flags & 0x800));
                if (per_sample && count > r.remaining() / per_sample) invalid(box.offset, "trun sample count");
                for (std::uint32_t i = 0; i < count; ++i) {
                    const auto duration = trun_flags & 0x100 ? r.u32() : d.duration;
                    const auto size = trun_flags & 0x200 ? r.u32() : d.size;
                    if (trun_flags & 0x400) r.u32();
                    // Section 6.2.2: CTS equals DTS in an IAMF track; other tracks (video
                    // with B-frames) have offsets of either sign (trun version 1).
                    const auto composition = trun_flags & 0x800 ? r.u32() : 0;
                    own([&] {
                        if (composition) invalid(box.offset, "composition offsets in an IAMF track");
                        track->fragmented = true;
                        add_sample(*track, {position, size, duration, decode_time, d.description - 1}, box.offset);
                    });
                    if (size > std::numeric_limits<std::uint64_t>::max() - position) invalid(box.offset, "data offset");
                    position += size;
                    decode_time += duration;
                }
            }
            own([&] {
                auto& roll = rolls[id];
                const auto local = roll_descriptions(boxes);
                const auto default_index = local && local->default_index ? 0x10000 + local->default_index
                                           : roll.movie                   ? roll.movie->default_index
                                                                          : 0;
                roll.associate(track->samples.size() - first_sample, roll_mapping(boxes), local, default_index,
                               traf.offset);
            });
            next_time[id] = decode_time;
            previous_end = position;
        }
    }

    // Each track's 'roll' distance, once every sample has its groups.
    // A track that maps no sample takes the implied association.
    void finish_rolls() {
        for (auto& track : file.tracks) {
            const auto& roll = rolls[track.track_id];
            track.roll_implied = !roll.mapped && roll.implied_members;
            const auto& distances = track.roll_implied ? roll.implied_distances : roll.distances;
            if (distances.size() > 1)
                invalid(track.roll_implied ? roll.implied_conflict : roll.conflict,
                        "an IAMF track with several roll distances");
            if (!distances.empty()) track.roll_distance = *distances.begin();
            track.roll_samples = track.roll_implied ? roll.implied_members : roll.members;
        }
    }
};

} // namespace

IamfMp4File read_iamf_mp4(std::uint64_t file_size, const IamfMp4ReadAt& read, const IamfMp4Limits& limits) {
    IamfMp4File file;
    try {
        auto load = [&](std::uint64_t offset, std::uint64_t size) {
            if (size > limits.max_box_bytes) fail(IamfMp4Status::unsupported, offset, "box larger than the limit");
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
            if (!read(offset, bytes)) fail(IamfMp4Status::read_error, offset, "read failed");
            return bytes;
        };
        std::vector<std::pair<Box, std::vector<std::uint8_t>>> moov, moofs;
        for (std::uint64_t at = 0; at < file_size;) {
            if (file_size - at < 8) {
                if (!at) fail(IamfMp4Status::not_mp4, 0, "not an ISO base media file");
                invalid(at, "truncated box header");
            }
            const auto head = load(at, std::min<std::uint64_t>(16, file_size - at));
            Cursor c(head, at);
            std::uint64_t size = c.u32();
            const auto type = c.u32();
            std::uint64_t header = 8;
            if (!at && type != code("ftyp")) fail(IamfMp4Status::not_mp4, 0, "no ftyp box at the start");
            if (size == 1) {
                if (c.remaining() < 8) invalid(at, "truncated box header");
                size = c.u64();
                header = 16;
            } else if (size == 0) {
                size = file_size - at;
            }
            if (size < header || size > file_size - at) invalid(at, "box extends past the end of the file");
            if (type == code("moov") || type == code("moof")) {
                if (type == code("moov") && !moov.empty()) invalid(at, "two moov boxes");
                auto body = load(at + header, size - header);
                Box box{type, {}, at, at + header};
                (type == code("moov") ? moov : moofs).emplace_back(box, std::move(body));
            }
            at += size;
        }
        if (moov.empty()) invalid(0, "no moov box");
        Parser parser{file_size, limits, file};
        auto& [movie, movie_bytes] = moov.front();
        movie.body = movie_bytes;
        parser.movie(movie);
        for (auto& [box, bytes] : moofs) {
            box.body = bytes;
            parser.fragment(box);
        }
        parser.remove_dropped();
        parser.finish_rolls();
        if (file.tracks.empty()) {
            const auto first = std::ranges::find_if(file.all_tracks, &IamfMp4TrackSummary::iamf);
            if (first == file.all_tracks.end()) fail(IamfMp4Status::no_iamf_track, 0, "no IAMF track");
            // No IAMF track is readable: the file reports the first one's reason.
            file.status = first->status;
            file.error_offset = first->error_offset;
            file.message = first->message;
            return file;
        }
        file.status = IamfMp4Status::ok;
    } catch (const Failure& failure) {
        file.status = failure.status;
        file.error_offset = failure.offset;
        file.message = failure.message;
        file.tracks.clear();
        file.all_tracks.clear();
    }
    return file;
}

std::size_t iamf_mp4_preroll_start(std::size_t target, std::int16_t roll_distance) noexcept {
    const std::size_t frames = roll_distance < 0 ? std::size_t(-std::int32_t(roll_distance)) : 0;
    return target > frames ? target - frames : 0;
}

std::size_t iamf_mp4_run_start(const IamfMp4Track& track, std::size_t sample) noexcept {
    const auto& samples = track.samples;
    if (sample >= samples.size()) return sample;
    while (sample > 0 && samples[sample - 1].entry == samples[sample].entry) --sample;
    return sample;
}

std::size_t iamf_mp4_preroll_start(const IamfMp4Track& track, std::size_t target) noexcept {
    return std::max(iamf_mp4_preroll_start(target, track.roll_distance.value_or(0)), iamf_mp4_run_start(track, target));
}

} // namespace ooa
