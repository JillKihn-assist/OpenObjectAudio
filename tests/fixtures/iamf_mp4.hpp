// SPDX-License-Identifier: Apache-2.0
// ISO base media files with an IAMF track (IAMF v2.0.0 section 6) for the
// adapter and CLI tests: the descriptors go into the 'iacb' box and each
// temporal unit, without its temporal delimiter, into one sample.
#pragma once

#include "iamf_stream.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>

namespace iamf_mp4_fixture {

using iamf_fixture::append;
using iamf_fixture::be16;
using iamf_fixture::be32;
using iamf_fixture::Bytes;
using iamf_fixture::tag;

// An IA sequence split as an IAMF track stores it.
struct Sequence {
    Bytes descriptors;
    std::vector<Bytes> units;              // Temporal units without temporal delimiters.
    std::vector<std::uint32_t> durations;  // Samples, trimmed-at-end samples excluded.

    // The raw IA sequence: descriptors, then each unit after a temporal delimiter.
    Bytes raw() const {
        Bytes out = descriptors;
        for (const auto& unit : units) {
            append(out, iamf_fixture::obu(iamf_fixture::temporal_delimiter, {}));
            append(out, unit);
        }
        return out;
    }
};

// Two mix presentations over the same two elements: object element 10 (one
// object, substream 0, tone 0) and stereo element 20 (substream 1, tones 1
// and 2). Mix presentation 1, "object and bed", places the object at +30
// degrees for units 0 and 1 and at +110 degrees from unit 2, with the bed. Mix
// presentation 2, "object alone", keeps the object at the default of its
// position definition, -30 degrees. Units of 480 samples; the audio frames of
// the last unit trim 80 samples at the end.
inline Sequence presentations() {
    using namespace iamf_fixture;
    constexpr unsigned frame = 480, count = 4, trim = 80;
    Sequence s;
    append(s.descriptors, ia_sequence_header());
    append(s.descriptors, lpcm_codec_config(1, frame));
    append(s.descriptors, object_element(10, 1, {0}));
    append(s.descriptors, channel_element(20, 1, {1}, 1, 1));
    append(s.descriptors, mix_presentation_obu(1, 48000, {{10, 30, 0, 40, {{30, 0, 127}}}, {20, 31, 0, {}, {}}}, 32,
                                               {{"en-us", "object and bed"}}));
    append(s.descriptors,
           mix_presentation_obu(2, 48000, {{10, 33, 0, 41, {{-30, 0, 127}}}}, 34, {{"en-us", "object alone"}}));
    for (unsigned u = 0; u < count; ++u) {
        Bytes unit;
        append(unit, polar_block(40, {{frame, 0, {{u < 2 ? 30 : 110, 0, 127}}}}));
        std::vector<std::int16_t> object(frame), bed(2 * frame);
        for (unsigned n = 0; n < frame; ++n) {
            const auto at = std::int64_t(u) * frame + n;
            object[n] = tone(0, at);
            bed[2 * n] = tone(1, at);
            bed[2 * n + 1] = tone(2, at);
        }
        const unsigned cut = u + 1 == count ? trim : 0;
        append(unit, lpcm_frame(0, object, cut));
        append(unit, lpcm_frame(1, bed, cut));
        s.units.push_back(std::move(unit));
        s.durations.push_back(frame - cut);
    }
    return s;
}

// Where the 'roll' sample group of the IAMF tracks is written (ISO/IEC 14496-12
// 8.9). Every placement but movie_unmapped puts every sample in the group, the
// described ones only by implication.
enum class RollPlacement {
    movie,            // 'sgpd' in 'stbl'; an 'sbgp' in 'stbl', or in each 'traf' naming the movie entry.
    movie_default,    // A version 2 'sgpd' in 'stbl' whose default entry covers every sample.
    fragment,         // 'sgpd' and 'sbgp' in each 'traf' (fragmented files).
    fragment_default, // A version 2 'sgpd' in each 'traf' (fragmented files).
    movie_unmapped,   // 'sgpd' and 'sbgp' in 'stbl' only, which hold no sample of a fragmented file.
    movie_described,  // A version 1 'sgpd' in 'stbl' and no 'sbgp' anywhere, as libiamf's files have.
    fragment_described, // A version 1 'sgpd' in each 'traf' and no 'sbgp' anywhere.
};

// A video track beside the IAMF tracks, with composition offsets as B-frames have.
struct Video {
    bool before = true;               // Its 'trak' and each of its 'traf' boxes precede the IAMF ones.
    std::int32_t composition_offset{}; // Of every other sample; negative ones use version 1 boxes.
};
constexpr unsigned video_samples = 6, video_duration = 3000, video_timescale = 90000;

struct Options {
    bool fragmented = false;
    unsigned fragments = 1;          // Movie fragments, each with its share of the samples.
    bool base_is_moof = true;        // tfhd default-base-is-moof; otherwise the legacy base.
    bool co64 = false;
    unsigned samples_per_chunk = 1;
    bool leading_track = false;      // A non-IAMF audio track without samples before every other track.
    std::optional<Video> video;
    std::vector<unsigned> iacb_versions{1}; // One IAMF track per entry, each with its iacb version.
    std::vector<Sequence> more_iamf;        // Further IAMF tracks, each with its own sequence.
    bool second_entry = false;       // A second sample entry in the IAMF tracks.
    bool composition_offsets = false; // In the IAMF tracks.
    bool large_mdat = false;         // 64-bit mdat size.
    std::uint32_t extra_timed_samples = 0; // stts claims samples that stsz lacks.
    std::uint64_t chunk_offset_shift = 0;  // Added to every chunk offset.
    std::vector<std::pair<std::uint64_t, std::int64_t>> edits; // segment_duration, media_time
    std::optional<std::int16_t> roll;
    RollPlacement roll_placement = RollPlacement::movie;
    std::optional<std::uint32_t> roll_members; // An 'sbgp' that maps only the first samples.
    std::uint32_t timescale = 48000;
};

inline void be64(Bytes& out, std::uint64_t value) {
    be32(out, static_cast<std::uint32_t>(value >> 32));
    be32(out, static_cast<std::uint32_t>(value));
}
inline Bytes box(std::string_view type, const Bytes& body) {
    Bytes out;
    be32(out, static_cast<std::uint32_t>(8 + body.size()));
    tag(out, type);
    append(out, body);
    return out;
}
inline Bytes full(std::string_view type, unsigned version, std::uint32_t flags, const Bytes& body) {
    Bytes b;
    be32(b, version << 24 | flags);
    append(b, body);
    return box(type, b);
}

inline Bytes audio_entry(std::string_view type, const Bytes& children) {
    Bytes b(6, 0);       // reserved
    be16(b, 1);          // data_reference_index
    Bytes fields(8, 0);  // reserved; version 0
    append(b, fields);
    be16(b, 0);          // channelcount: 0 for IAMF
    be16(b, 16);         // samplesize
    be16(b, 0);
    be16(b, 0);
    be32(b, 0);          // samplerate: 0 for IAMF
    append(b, children);
    return box(type, b);
}

// A VisualSampleEntry('avc1') without its configuration: the reader only skips video tracks.
inline Bytes video_entry() {
    Bytes b(6, 0);
    be16(b, 1);
    append(b, Bytes(16, 0));
    be16(b, 320);
    be16(b, 240);
    be32(b, 0x00480000);
    be32(b, 0x00480000);
    be32(b, 0);
    be16(b, 1);
    append(b, Bytes(32, 0));
    be16(b, 0x18);
    be16(b, 0xffff);
    return box("avc1", b);
}

inline Bytes iacb(const Bytes& descriptors, unsigned version) {
    Bytes b{static_cast<std::uint8_t>(version)};
    iamf_fixture::leb128(b, descriptors.size());
    append(b, descriptors);
    return box("iacb", b);
}

inline Bytes track_box(std::uint32_t id, std::uint32_t timescale, const Bytes& entries, std::uint32_t entry_count,
                       const Bytes& tables, const Bytes& edts, std::string_view handler = "soun") {
    Bytes tkhd;
    be32(tkhd, 0);
    be32(tkhd, 0);
    be32(tkhd, id);
    Bytes rest(4 + 4 + 8 + 2 + 2 + 2 + 2 + 36 + 4 + 4, 0);
    append(tkhd, rest);
    Bytes mdhd;
    be32(mdhd, 0);
    be32(mdhd, 0);
    be32(mdhd, timescale);
    be32(mdhd, 0);
    be16(mdhd, 0x55c4); // und
    be16(mdhd, 0);
    Bytes hdlr(4, 0);
    tag(hdlr, handler);
    append(hdlr, Bytes(13, 0));
    Bytes stsd;
    be32(stsd, entry_count);
    append(stsd, entries);
    Bytes stbl = full("stsd", 0, 0, stsd);
    append(stbl, tables);
    Bytes dref;
    be32(dref, 1);
    append(dref, full("url ", 0, 1, {}));
    Bytes minf = handler == "vide" ? full("vmhd", 0, 1, Bytes(8, 0)) : full("smhd", 0, 0, Bytes(4, 0));
    append(minf, box("dinf", full("dref", 0, 0, dref)));
    append(minf, box("stbl", stbl));
    Bytes mdia = full("mdhd", 0, 0, mdhd);
    append(mdia, full("hdlr", 0, 0, hdlr));
    append(mdia, box("minf", minf));
    Bytes trak = full("tkhd", 0, 7, tkhd);
    append(trak, edts);
    append(trak, box("mdia", mdia));
    return box("trak", trak);
}

inline Bytes empty_tables() {
    Bytes t = full("stts", 0, 0, Bytes(4, 0));
    append(t, full("stsc", 0, 0, Bytes(4, 0)));
    append(t, full("stsz", 0, 0, Bytes(8, 0)));
    append(t, full("stco", 0, 0, Bytes(4, 0)));
    return t;
}

// A 'roll' sample group description with one entry; version 2 makes it the default.
inline Bytes roll_description(std::int16_t distance, unsigned version) {
    Bytes b;
    tag(b, "roll");
    be32(b, 2); // default_length
    if (version >= 2) be32(b, 1); // default_group_description_index
    be32(b, 1);
    be16(b, static_cast<std::uint16_t>(distance));
    return full("sgpd", version, 0, b);
}
// One run of samples in a 'roll' group.
inline Bytes roll_mapping(std::uint32_t samples, std::uint32_t index) {
    Bytes b;
    tag(b, "roll");
    be32(b, 1);
    be32(b, samples);
    be32(b, index);
    return full("sbgp", 0, 0, b);
}

// One track as the file stores it: its samples, durations and composition offsets.
struct TrackData {
    std::uint32_t id{};
    bool iamf{};
    unsigned iacb_version{1};
    Bytes descriptors;
    std::vector<Bytes> samples;
    std::vector<std::uint32_t> durations;
    std::vector<std::int32_t> offsets; // Composition offsets.
};

inline std::vector<TrackData> tracks_of(const Sequence& s, const Options& o) {
    std::vector<TrackData> out;
    std::uint32_t id = o.leading_track ? 2 : 1;
    auto video = [&] {
        TrackData v{id++, false};
        for (unsigned i = 0; i < video_samples; ++i) {
            v.samples.push_back(Bytes(20 + i, static_cast<std::uint8_t>(0xe0 + i)));
            v.durations.push_back(video_duration);
            v.offsets.push_back(i % 2 ? o.video->composition_offset : 0);
        }
        out.push_back(std::move(v));
    };
    if (o.video && o.video->before) video();
    for (const auto version : o.iacb_versions) {
        TrackData a{id++, true, version, s.descriptors, s.units, s.durations};
        a.offsets.assign(s.units.size(), o.composition_offsets ? 1 : 0);
        out.push_back(std::move(a));
    }
    for (const auto& more : o.more_iamf) {
        TrackData a{id++, true, 1, more.descriptors, more.units, more.durations};
        a.offsets.assign(more.units.size(), 0);
        out.push_back(std::move(a));
    }
    if (o.video && !o.video->before) video();
    return out;
}

// The whole file. Without fragments the media data follows 'ftyp' and 'moov'
// comes last; with fragments 'moov' holds empty tables and each 'moof' is
// followed by its own 'mdat'. Track IDs follow 'moov' order from 1.
inline Bytes write(const Sequence& s, const Options& o = {}) {
    Bytes ftyp;
    tag(ftyp, "iso6");
    be32(ftyp, 0);
    tag(ftyp, "iso6");
    tag(ftyp, "iamf");
    const auto file_type = box("ftyp", ftyp);
    const auto tracks = tracks_of(s, o);
    const std::uint32_t next_id = tracks.empty() ? 2 : tracks.back().id + 1;

    Bytes mvhd;
    be32(mvhd, 0);
    be32(mvhd, 0);
    be32(mvhd, o.timescale);
    be32(mvhd, 0);
    append(mvhd, Bytes(4 + 2 + 2 + 8 + 36 + 24, 0));
    be32(mvhd, next_id);
    auto entries_of = [&](const TrackData& track) {
        if (!track.iamf) return video_entry();
        Bytes entries = audio_entry("iamf", iacb(track.descriptors, track.iacb_version));
        if (o.second_entry) append(entries, audio_entry("iamf", iacb(track.descriptors, track.iacb_version)));
        return entries;
    };
    Bytes edts;
    if (!o.edits.empty()) {
        Bytes elst;
        be32(elst, static_cast<std::uint32_t>(o.edits.size()));
        for (const auto& [duration, media_time] : o.edits) {
            be32(elst, static_cast<std::uint32_t>(duration));
            be32(elst, static_cast<std::uint32_t>(media_time));
            be16(elst, 1);
            be16(elst, 0);
        }
        edts = box("edts", full("elst", 0, 0, elst));
    }
    const bool negative = o.video && o.video->composition_offset < 0;
    auto movie = [&](const std::vector<Bytes>& tables, bool fragmented) {
        Bytes moov = full("mvhd", 0, 0, mvhd);
        if (fragmented) {
            Bytes mvex;
            for (const auto& track : tracks) {
                Bytes trex;
                be32(trex, track.id);
                be32(trex, 1);
                be32(trex, 0);
                be32(trex, 0);
                be32(trex, 0);
                append(mvex, full("trex", 0, 0, trex));
            }
            append(moov, box("mvex", mvex));
        }
        if (o.leading_track) append(moov, track_box(1, o.timescale, audio_entry("mp4a", {}), 1, empty_tables(), {}));
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            const auto& track = tracks[i];
            if (track.iamf)
                append(moov, track_box(track.id, o.timescale, entries_of(track), o.second_entry ? 2 : 1, tables[i], edts));
            else
                append(moov, track_box(track.id, video_timescale, entries_of(track), 1, tables[i], {}, "vide"));
        }
        return box("moov", moov);
    };
    auto roll_tables = [&](std::uint32_t samples, bool fragmented) {
        Bytes out;
        if (!o.roll) return out;
        switch (o.roll_placement) {
        case RollPlacement::movie:
            append(out, roll_description(*o.roll, 1));
            if (!fragmented) append(out, roll_mapping(o.roll_members.value_or(samples), 1));
            break;
        case RollPlacement::movie_default:
            append(out, roll_description(*o.roll, 2));
            break;
        case RollPlacement::movie_unmapped:
            append(out, roll_description(*o.roll, 1));
            append(out, roll_mapping(samples, 1));
            break;
        case RollPlacement::movie_described:
            append(out, roll_description(*o.roll, 1));
            break;
        default:
            break;
        }
        return out;
    };
    auto roll_fragment = [&](std::uint32_t samples) {
        Bytes out;
        if (!o.roll) return out;
        if (o.roll_placement == RollPlacement::movie) append(out, roll_mapping(o.roll_members.value_or(samples), 1));
        if (o.roll_placement == RollPlacement::fragment) {
            append(out, roll_description(*o.roll, 1));
            append(out, roll_mapping(o.roll_members.value_or(samples), 0x10001));
        }
        if (o.roll_placement == RollPlacement::fragment_default) append(out, roll_description(*o.roll, 2));
        if (o.roll_placement == RollPlacement::fragment_described) append(out, roll_description(*o.roll, 1));
        return out;
    };

    if (!o.fragmented) {
        Bytes payload;
        for (const auto& track : tracks)
            for (const auto& sample : track.samples) append(payload, sample);
        Bytes mdat;
        if (o.large_mdat) {
            be32(mdat, 1);
            tag(mdat, "mdat");
            be64(mdat, 16 + payload.size());
        } else {
            be32(mdat, static_cast<std::uint32_t>(8 + payload.size()));
            tag(mdat, "mdat");
        }
        std::uint64_t at = file_type.size() + mdat.size();
        append(mdat, payload);
        std::vector<Bytes> all_tables;
        for (const auto& track : tracks) {
            const auto count = static_cast<std::uint32_t>(track.samples.size());
            Bytes stts;
            be32(stts, count + (track.iamf && o.extra_timed_samples ? 1 : 0));
            for (const auto d : track.durations) {
                be32(stts, 1);
                be32(stts, d);
            }
            if (track.iamf && o.extra_timed_samples) {
                be32(stts, o.extra_timed_samples);
                be32(stts, 480);
            }
            Bytes stsz;
            be32(stsz, 0);
            be32(stsz, count);
            for (const auto& sample : track.samples) be32(stsz, static_cast<std::uint32_t>(sample.size()));
            const unsigned per_chunk = track.iamf ? std::max(1u, o.samples_per_chunk) : count;
            Bytes stsc, offsets;
            be32(stsc, 1);
            be32(stsc, 1);
            be32(stsc, per_chunk);
            be32(stsc, 1);
            std::vector<std::uint64_t> chunks;
            for (std::uint32_t i = 0; i < count; ++i) {
                if (i % per_chunk == 0) chunks.push_back(at + (track.iamf ? o.chunk_offset_shift : 0));
                at += track.samples[i].size();
            }
            if (count % per_chunk) throw std::runtime_error("the last chunk would be short");
            const bool wide = track.iamf && o.co64;
            be32(offsets, static_cast<std::uint32_t>(chunks.size()));
            for (const auto chunk : chunks) wide ? be64(offsets, chunk) : be32(offsets, static_cast<std::uint32_t>(chunk));
            Bytes tables = full("stts", 0, 0, stts);
            append(tables, full("stsc", 0, 0, stsc));
            append(tables, full("stsz", 0, 0, stsz));
            append(tables, full(wide ? "co64" : "stco", 0, 0, offsets));
            if (std::ranges::any_of(track.offsets, [](std::int32_t v) { return v != 0; })) {
                Bytes ctts;
                be32(ctts, count);
                for (const auto offset : track.offsets) {
                    be32(ctts, 1);
                    be32(ctts, static_cast<std::uint32_t>(offset));
                }
                append(tables, full("ctts", track.iamf || !negative ? 0 : 1, 0, ctts));
            }
            if (track.iamf) append(tables, roll_tables(count, false));
            all_tables.push_back(std::move(tables));
        }
        Bytes out = file_type;
        append(out, mdat);
        append(out, movie(all_tables, false));
        return out;
    }

    std::vector<Bytes> all_tables;
    for (const auto& track : tracks) {
        Bytes tables = empty_tables();
        if (track.iamf) append(tables, roll_tables(0, true));
        all_tables.push_back(std::move(tables));
    }
    Bytes out = file_type;
    append(out, movie(all_tables, true));
    const unsigned parts = std::max(1u, o.fragments);
    std::vector<std::uint64_t> decode(tracks.size(), 0);
    for (unsigned f = 0; f < parts; ++f) {
        // Each track's share of samples in this fragment, its data following the previous track's.
        auto range = [&](const TrackData& track) {
            const auto count = static_cast<std::uint32_t>(track.samples.size());
            return std::pair{count * f / parts, count * (f + 1) / parts};
        };
        Bytes payload;
        for (const auto& track : tracks) {
            const auto [first, end] = range(track);
            for (std::uint32_t i = first; i < end; ++i) append(payload, track.samples[i]);
        }
        auto fragment = [&](std::uint64_t moof_size) {
            Bytes moof;
            Bytes mfhd;
            be32(mfhd, f + 1);
            append(moof, full("mfhd", 0, 0, mfhd));
            std::uint64_t data = moof_size + 8; // From the start of 'moof' to this track's data.
            for (std::size_t t = 0; t < tracks.size(); ++t) {
                const auto& track = tracks[t];
                const auto [first, end] = range(track);
                Bytes tfhd;
                be32(tfhd, track.id);
                Bytes tfdt;
                be64(tfdt, decode[t]);
                const bool offsets = std::ranges::any_of(track.offsets, [](std::int32_t v) { return v != 0; });
                // The legacy base of a later traf is the end of the previous one's data.
                const bool data_offset = o.base_is_moof || t == 0;
                Bytes trun;
                be32(trun, end - first);
                if (data_offset) be32(trun, static_cast<std::uint32_t>(data));
                for (std::uint32_t i = first; i < end; ++i) {
                    be32(trun, track.durations[i]);
                    be32(trun, static_cast<std::uint32_t>(track.samples[i].size()));
                    if (offsets) be32(trun, static_cast<std::uint32_t>(track.offsets[i]));
                    data += track.samples[i].size();
                }
                const std::uint32_t flags = (data_offset ? 0x1 : 0) | 0x300 | (offsets ? 0x800 : 0);
                Bytes traf = full("tfhd", 0, o.base_is_moof ? 0x20000 : 0, tfhd);
                append(traf, full("tfdt", 1, 0, tfdt));
                append(traf, full("trun", track.iamf || !negative ? 0 : 1, flags, trun));
                if (track.iamf) append(traf, roll_fragment(end - first));
                append(moof, box("traf", traf));
            }
            return box("moof", moof);
        };
        const auto size = fragment(0).size();
        append(out, fragment(size));
        append(out, box("mdat", payload));
        for (std::size_t t = 0; t < tracks.size(); ++t) {
            const auto [first, end] = range(tracks[t]);
            for (std::uint32_t i = first; i < end; ++i) decode[t] += tracks[t].durations[i];
        }
    }
    return out;
}

} // namespace iamf_mp4_fixture
