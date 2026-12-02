// SPDX-License-Identifier: Apache-2.0
// ISO base media files with an IAMF track (IAMF v2.0.0 section 6) for the
// adapter and CLI tests: the descriptors go into the 'iacb' box and each
// temporal unit, without its temporal delimiter, into one sample.
#pragma once

#include "iamf_stream.hpp"

#include <optional>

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

struct Options {
    bool fragmented = false;
    unsigned fragments = 1;          // Movie fragments, each with its share of the samples.
    bool base_is_moof = true;        // tfhd default-base-is-moof; otherwise the legacy base.
    bool co64 = false;
    unsigned samples_per_chunk = 1;
    bool leading_track = false;      // A non-IAMF audio track before the IAMF track.
    bool iamf_track = true;
    bool second_entry = false;       // A second sample entry in the IAMF track.
    unsigned iacb_version = 1;
    bool composition_offsets = false;
    bool large_mdat = false;         // 64-bit mdat size.
    std::uint32_t extra_timed_samples = 0; // stts claims samples that stsz lacks.
    std::uint64_t chunk_offset_shift = 0;  // Added to every chunk offset.
    std::vector<std::pair<std::uint64_t, std::int64_t>> edits; // segment_duration, media_time
    std::optional<std::int16_t> roll;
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

inline Bytes iacb(const Bytes& descriptors, unsigned version) {
    Bytes b{static_cast<std::uint8_t>(version)};
    iamf_fixture::leb128(b, descriptors.size());
    append(b, descriptors);
    return box("iacb", b);
}

inline Bytes track_box(std::uint32_t id, std::uint32_t timescale, const Bytes& entries, std::uint32_t entry_count,
                       const Bytes& tables, const Bytes& edts) {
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
    tag(hdlr, "soun");
    append(hdlr, Bytes(13, 0));
    Bytes stsd;
    be32(stsd, entry_count);
    append(stsd, entries);
    Bytes stbl = full("stsd", 0, 0, stsd);
    append(stbl, tables);
    Bytes dref;
    be32(dref, 1);
    append(dref, full("url ", 0, 1, {}));
    Bytes minf = full("smhd", 0, 0, Bytes(4, 0));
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

inline Bytes roll_group(std::int16_t distance, std::uint32_t samples) {
    Bytes sgpd;
    tag(sgpd, "roll");
    be32(sgpd, 2); // default_length
    be32(sgpd, 1);
    be16(sgpd, static_cast<std::uint16_t>(distance));
    Bytes sbgp;
    tag(sbgp, "roll");
    be32(sbgp, 1);
    be32(sbgp, samples);
    be32(sbgp, 1);
    Bytes out = full("sgpd", 1, 0, sgpd);
    append(out, full("sbgp", 0, 0, sbgp));
    return out;
}

// The whole file. Without fragments the media data follows 'ftyp' and 'moov'
// comes last; with fragments 'moov' holds empty tables and each 'moof' is
// followed by its own 'mdat'.
inline Bytes write(const Sequence& s, const Options& o = {}) {
    Bytes ftyp;
    tag(ftyp, "iso6");
    be32(ftyp, 0);
    tag(ftyp, "iso6");
    tag(ftyp, "iamf");
    const auto file_type = box("ftyp", ftyp);
    const std::uint32_t iamf_id = o.leading_track ? 2 : 1;

    Bytes mvhd;
    be32(mvhd, 0);
    be32(mvhd, 0);
    be32(mvhd, o.timescale);
    be32(mvhd, 0);
    append(mvhd, Bytes(4 + 2 + 2 + 8 + 36 + 24, 0));
    be32(mvhd, iamf_id + 1);
    Bytes entries = audio_entry("iamf", iacb(s.descriptors, o.iacb_version));
    if (o.second_entry) append(entries, audio_entry("iamf", iacb(s.descriptors, o.iacb_version)));
    const std::uint32_t entry_count = o.second_entry ? 2 : 1;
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
    const auto leading = o.leading_track
                             ? track_box(1, o.timescale, audio_entry("mp4a", {}), 1, empty_tables(), {})
                             : Bytes{};
    auto movie = [&](const Bytes& iamf_tables, bool fragmented) {
        Bytes moov = full("mvhd", 0, 0, mvhd);
        if (fragmented) {
            Bytes trex;
            be32(trex, iamf_id);
            be32(trex, 1);
            be32(trex, 0);
            be32(trex, 0);
            be32(trex, 0);
            append(moov, box("mvex", full("trex", 0, 0, trex)));
        }
        append(moov, leading);
        if (o.iamf_track) append(moov, track_box(iamf_id, o.timescale, entries, entry_count, iamf_tables, edts));
        return box("moov", moov);
    };
    const auto count = static_cast<std::uint32_t>(s.units.size());

    if (!o.fragmented) {
        Bytes payload;
        for (const auto& unit : s.units) append(payload, unit);
        Bytes mdat;
        if (o.large_mdat) {
            be32(mdat, 1);
            tag(mdat, "mdat");
            be64(mdat, 16 + payload.size());
        } else {
            be32(mdat, static_cast<std::uint32_t>(8 + payload.size()));
            tag(mdat, "mdat");
        }
        const std::uint64_t data = file_type.size() + mdat.size();
        append(mdat, payload);

        Bytes stts;
        be32(stts, count + (o.extra_timed_samples ? 1 : 0));
        for (const auto d : s.durations) {
            be32(stts, 1);
            be32(stts, d);
        }
        if (o.extra_timed_samples) {
            be32(stts, o.extra_timed_samples);
            be32(stts, 480);
        }
        Bytes stsz;
        be32(stsz, 0);
        be32(stsz, count);
        for (const auto& unit : s.units) be32(stsz, static_cast<std::uint32_t>(unit.size()));
        const unsigned per_chunk = std::max(1u, o.samples_per_chunk);
        Bytes stsc, offsets;
        be32(stsc, 1);
        be32(stsc, 1);
        be32(stsc, per_chunk);
        be32(stsc, 1);
        std::vector<std::uint64_t> chunks;
        std::uint64_t at = data;
        for (std::uint32_t i = 0; i < count; ++i) {
            if (i % per_chunk == 0) chunks.push_back(at + o.chunk_offset_shift);
            at += s.units[i].size();
        }
        if (count % per_chunk) throw std::runtime_error("the last chunk would be short");
        be32(offsets, static_cast<std::uint32_t>(chunks.size()));
        for (const auto chunk : chunks) o.co64 ? be64(offsets, chunk) : be32(offsets, static_cast<std::uint32_t>(chunk));
        Bytes tables = full("stts", 0, 0, stts);
        append(tables, full("stsc", 0, 0, stsc));
        append(tables, full("stsz", 0, 0, stsz));
        append(tables, full(o.co64 ? "co64" : "stco", 0, 0, offsets));
        if (o.composition_offsets) {
            Bytes ctts;
            be32(ctts, 1);
            be32(ctts, count);
            be32(ctts, 1);
            append(tables, full("ctts", 0, 0, ctts));
        }
        if (o.roll) append(tables, roll_group(*o.roll, count));
        Bytes out = file_type;
        append(out, mdat);
        append(out, movie(tables, false));
        return out;
    }

    Bytes tables = empty_tables();
    if (o.roll) append(tables, roll_group(*o.roll, 0));
    Bytes out = file_type;
    append(out, movie(tables, true));
    const unsigned parts = std::max(1u, o.fragments);
    std::uint64_t decode = 0;
    for (unsigned f = 0; f < parts; ++f) {
        const std::uint32_t first = count * f / parts, end = count * (f + 1) / parts;
        Bytes payload;
        for (std::uint32_t i = first; i < end; ++i) append(payload, s.units[i]);
        auto fragment = [&](std::uint32_t data_offset) {
            Bytes tfhd;
            be32(tfhd, iamf_id);
            Bytes tfdt;
            be64(tfdt, decode);
            Bytes trun;
            be32(trun, end - first);
            be32(trun, data_offset);
            for (std::uint32_t i = first; i < end; ++i) {
                be32(trun, s.durations[i]);
                be32(trun, static_cast<std::uint32_t>(s.units[i].size()));
            }
            Bytes traf = full("tfhd", 0, o.base_is_moof ? 0x20000 : 0, tfhd);
            append(traf, full("tfdt", 1, 0, tfdt));
            append(traf, full("trun", 0, 0x301, trun));
            Bytes mfhd;
            be32(mfhd, f + 1);
            Bytes moof = full("mfhd", 0, 0, mfhd);
            append(moof, box("traf", traf));
            return box("moof", moof);
        };
        const auto size = fragment(0).size();
        append(out, fragment(static_cast<std::uint32_t>(size + 8)));
        append(out, box("mdat", payload));
        for (std::uint32_t i = first; i < end; ++i) decode += s.durations[i];
    }
    return out;
}

} // namespace iamf_mp4_fixture
