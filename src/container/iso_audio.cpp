// SPDX-License-Identifier: Apache-2.0
#include "iso_audio.hpp"
#include "coded_audio_track.hpp"
#include "iso_fragments.hpp"
#include "sample_time.hpp"
#include "../byte_order.hpp"

#include <array>
#include <bit>
#include <charconv>

namespace ooa::container {
namespace {
using namespace mp4;

bool mov_start(std::uint32_t type) noexcept {
    return type == code("moov") || type == code("mdat") || type == code("wide") ||
           type == code("free") || type == code("skip");
}

Codec codec(std::uint32_t type) {
    switch (type) {
    case code("ac-3"): return Codec::ac3;
    case code("ec-3"): return Codec::eac3;
    case code("mlpa"): return Codec::truehd;
    case code("dtsc"):
    case code("dtsh"):
    case code("dtsl"):
    case code("dtse"): return Codec::dts;
    default: return Codec::unknown;
    }
}

void unprotected(const std::vector<Box>& boxes) {
    for (const auto& box : boxes) {
        switch (box.type) {
        case code("sgpd"):
        case code("sbgp"): {
            auto c = box.cursor();
            full_box(c);
            if (c.u32() != code("seig")) continue;
            break;
        }
        case code("sinf"):
        case code("senc"):
        case code("saiz"):
        case code("saio"):
        case code("uuid"): break;
        default: continue;
        }
        fail(Issue::unsupported, box.offset, "protected or auxiliary MP4 audio data");
    }
}

std::string_view text(const Box& box, std::size_t skip) {
    auto c = box.cursor();
    c.skip(skip);
    const auto bytes = c.take(c.remaining());
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// A movie-level iTunes tag supplies priming information only. Edit-list
// clipping is performed separately by the consumer on the original packets.
std::uint32_t priming_ticks(const std::vector<Box>& movie) {
    const auto* udta = find(movie, code("udta"));
    if (!udta) return 0;
    const auto user = children(udta->body, udta->body_offset);
    const auto* meta = find(user, code("meta"));
    if (!meta) return 0;
    auto c = meta->cursor();
    full_box(c);
    const auto tags = rest(c);
    const auto* ilst = find(tags, code("ilst"));
    if (!ilst) return 0;
    for (const auto& tag : children(ilst->body, ilst->body_offset)) {
        if (tag.type != code("----")) continue;
        const auto fields = children(tag.body, tag.body_offset);
        const auto* mean = find(fields, code("mean"));
        const auto* name = find(fields, code("name"));
        const auto* data = find(fields, code("data"));
        if (!mean || !name || !data || text(*mean, 4) != "com.apple.iTunes" || text(*name, 4) != "iTunSMPB")
            continue;
        auto value = text(*data, 8);
        const auto first = value.find_first_not_of(' ');
        if (first == value.npos) continue;
        const auto second = value.find_first_not_of(' ', value.find(' ', first));
        if (second == value.npos) continue;
        value.remove_prefix(second);
        const auto field = value.substr(0, value.find(' '));
        std::uint32_t ticks{};
        const auto end = field.data() + field.size();
        const auto parsed = std::from_chars(field.data(), end, ticks, 16);
        if (parsed.ec == std::errc{} && parsed.ptr == end) return ticks;
    }
    return 0;
}

struct Description {
    std::uint32_t rate{}, frames{};
    std::uint32_t minimum{};
};

// QuickTime v1 appends four packet fields. Its v2 sound description
// replaces the legacy rate and channel count with an extended record.
std::vector<Box> sound_entry(const Box& entry, const std::vector<Box>& info, container::AudioTrack& out) {
    auto c = entry.cursor();
    c.skip(6);
    local_media(info, static_cast<unsigned>(c.uint(2)), entry.offset, "audio");
    const auto version = c.uint(2);
    c.skip(6);
    out.channels = static_cast<unsigned>(c.uint(2));
    c.skip(6);
    const auto rate = c.u32();
    out.sample_rate = out.codec == Codec::truehd ? rate : rate >> 16;
    if (version == 1) {
        c.skip(16);
    } else if (version == 2) {
        if (c.u32() != 72) fail(Issue::unsupported, entry.offset, "unsupported QuickTime sound description");
        const auto frequency = std::bit_cast<double>(c.u64());
        if (!(frequency >= 1 && frequency <= INT32_MAX) || frequency != static_cast<unsigned>(frequency))
            invalid(entry.offset, "invalid QuickTime audio sample rate");
        out.sample_rate = static_cast<unsigned>(frequency);
        out.channels = c.u32();
        c.skip(20);
    } else if (version != 0) {
        fail(Issue::unsupported, entry.offset, "unsupported audio sample entry version");
    }
    auto boxes = rest(c);
    if (const auto* wave = unique_box(boxes, code("wave"))) {
        const auto nested = children(wave->body, wave->body_offset);
        if (const auto* frma = unique_box(nested, code("frma")))
            if (frma->cursor().u32() != entry.type) invalid(frma->offset, "QuickTime audio format mismatch");
        boxes.insert(boxes.end(), nested.begin(), nested.end());
    }
    unprotected(boxes);
    return boxes;
}

// ISO/IEC 14496-1 §7.2.2.3. Descriptor lengths use one to four big-endian
// groups of seven bits, including the fixed-width form used by MOV muxers.
Cursor descriptor(Cursor& parent, unsigned tag) {
    if (parent.uint(1) != tag) invalid(parent.offset() - 1, "unexpected MPEG-4 descriptor");
    std::size_t length{};
    for (unsigned i = 0; i < 4; ++i) {
        const auto byte = parent.uint(1);
        length = (length << 7) | static_cast<std::size_t>(byte & 127);
        if (!(byte & 128)) {
            const auto start = parent.offset();
            return {parent.take(length), start};
        }
    }
    invalid(parent.offset(), "invalid MPEG-4 descriptor length");
}

// The MP4 Registration Authority assigns object type 0xA9 to DTS Core.
// Only self-contained audio with the MP4 synchronization layer is indexed.
Description core_descriptor(const Box& esds, container::AudioTrack& out) {
    auto body = esds.cursor();
    if (body.u32()) fail(Issue::unsupported, esds.offset, "unsupported esds header");
    auto stream = descriptor(body, 3);
    stream.skip(2); // ES_ID
    if (body.remaining() || stream.uint(1) & 0xe0)
        fail(Issue::unsupported, esds.offset, "unsupported MPEG-4 stream dependencies");
    auto config = descriptor(stream, 4);
    if (config.uint(1) != 0xa9 || config.uint(1) != 0x15)
        fail(Issue::unsupported, esds.offset, "unsupported MPEG-4 audio object type");
    config.skip(11); // bufferSizeDB, maxBitrate and avgBitrate
    auto sync = descriptor(stream, 6);
    if (sync.uint(1) != 2 || sync.remaining() || stream.remaining() || config.remaining())
        fail(Issue::unsupported, esds.offset, "unsupported DTS Core descriptor extensions");
    if (!out.sample_rate) invalid(esds.offset, "missing DTS Core sample rate");
    out.codec = Codec::dts;
    out.decoder_config.assign(esds.body.begin(), esds.body.end());
    return {out.sample_rate, 0, 4};
}

Description describe(const Box& entry, const std::vector<Box>& boxes, container::AudioTrack& out) {
    if (entry.type == code("mp4a")) {
        if (const auto* esds = unique_box(boxes, code("esds"))) return core_descriptor(*esds, out);
    }
    if (out.codec == Codec::unknown) fail(Issue::unsupported, entry.offset, "unsupported MP4 audio codec");
    const auto type = out.codec == Codec::ac3 ? code("dac3") : out.codec == Codec::eac3 ? code("dec3")
                    : out.codec == Codec::truehd ? code("dmlp") : code("ddts");
    const auto* config = unique_box(boxes, type);
    if (!config && entry.type == code("dtse") && out.sample_rate)
        return {out.sample_rate, 0, 4}; // Legacy Express gets the AU duration from ExSS.
    if (!config) invalid(entry.offset, "missing MP4 audio configuration");
    const auto data = config->body;
    const auto where = config->offset;
    Description result{};
    if (out.codec == Codec::truehd) {
        if (data.size() != 10) invalid(where, "invalid dmlp length");
        const auto id = data[0] >> 4;
        const auto shift = id & 7;
        if (shift > 2 || out.sample_rate != ((id & 8 ? 44100u : 48000u) << shift))
            invalid(where, "TrueHD sample rate disagrees with dmlp");
        result = {out.sample_rate, 40u << shift, 8};
    } else if (out.codec == Codec::dts) {
        if (data.size() < 20) invalid(where, "truncated ddts");
        out.sample_rate = read_be<std::uint32_t>(data.data());
        if (!out.sample_rate || out.sample_rate > INT32_MAX) invalid(where, "invalid ddts sample rate");
        const auto nominal = 512u << (data[13] >> 6);
        result = {out.sample_rate, data[19] & 0x40 ? nominal * 3 / 2 : nominal, 4};
    } else {
        const bool ac3 = out.codec == Codec::ac3;
        if (ac3 ? data.size() != 3 : data.size() < 5) invalid(where, "invalid AC-3 family configuration");
        const auto fscod = data[ac3 ? 0 : 2] >> 6;
        constexpr unsigned frequencies[]{48000, 44100, 32000};
        if (fscod == 3 || out.sample_rate != frequencies[fscod])
            invalid(where, "AC-3 family sample rate disagrees with its configuration");
        if (!ac3) {
            auto c = config->cursor();
            const auto streams = (c.uint(2) & 7) + 1;
            for (unsigned i = 0; i < streams; ++i) {
                const auto description = c.uint(3);
                if ((description >> 22) != static_cast<unsigned>(fscod))
                    invalid(where, "inconsistent dec3 sample rates");
                if (description & 0x1e) c.skip(1); // dependent channel location
            }
        }
        result = {out.sample_rate, 1536, 6};
    }
    out.decoder_config.assign(data.begin(), data.end());
    return result;
}

struct Summary : container::AudioTrack {
    std::string handler;

    Summary() {
        status = Status::invalid_data;
        message = "missing MP4 sound track description";
    }
};

struct IsoFormat : CodedAudio {
    using Edit = container::Edit;
    struct Track {
        std::uint32_t index{}, track_id{}, timescale{};
        std::array<Description, 1> entries;
        std::vector<Packet> samples;
        std::vector<Edit> edits;
        std::int64_t phase{};
        bool fragmented{}, truehd{}, shortened{};
    };
    struct File : Result {
        std::uint32_t movie_timescale{}, track_count{};
        std::vector<Summary> all_tracks;
        std::vector<Track> tracks;
    };

    static constexpr auto composition_error = "composition offsets in an audio track";
    static constexpr bool quicktime = true;
    IsoFragments fragments;
    std::uint32_t priming{};
    std::uint64_t samples{};

    void movie_metadata(const std::vector<Box>& movie) {
        try {
            priming = priming_ticks(movie);
        } catch (const Failure&) {
            // Broken optional text metadata has no effect on packet timing.
        }
    }

    static void track_metadata(Summary& out, const std::vector<Box>& trak, Cursor& mdhd) {
        const auto language = mdhd.uint(2);
        for (const auto shift : {10, 5, 0}) {
            const auto letter = (language >> shift) & 31;
            if (!letter || letter > 26) {
                out.language.clear();
                break;
            }
            out.language += static_cast<char>('a' - 1 + letter);
        }
        if (const auto* udta = find(trak, code("udta"))) {
            const auto fields = children(udta->body, udta->body_offset);
            if (const auto* name = find(fields, code("name"))) out.name = text(*name, 0);
        }
    }

    static bool selected(const File& file) { return !file.tracks.empty(); }
    static bool select(File&, Summary& out, const std::vector<Box>& entries) {
        if (out.handler != "soun") return false;
        if (!entries.empty()) {
            out.sample_entry = fourcc(entries.front().type);
            out.codec = codec(entries.front().type);
        }
        return true;
    }

    void configure(Track& track, Summary& out, const std::vector<Box>& info, const std::vector<Box>& entries) const {
        if (entries.empty()) invalid(0, "empty audio sample description");
        const auto& entry = entries.front();
        if (!out.track_id || !unique_box(info, code("smhd"))) invalid(entry.offset, "invalid MP4 sound track");
        if (entries.size() != 1) fail(Issue::unsupported, entry.offset, "multiple MP4 audio sample descriptions");
        if (track.timescale > INT32_MAX) fail(Issue::unsupported, entry.offset, "MP4 media timescale out of range");
        out.timescale = track.timescale;
        if (entry.type == code("enca")) fail(Issue::unsupported, entry.offset, "encrypted MP4 audio track");
        const auto boxes = sound_entry(entry, info, out);
        track.entries.front() = describe(entry, boxes, out);
        track.truehd = out.codec == Codec::truehd;
        out.initial_padding = static_cast<std::uint64_t>(time::rescale(priming, out.sample_rate, out.timescale,
                                                                       time::Round::nearest));
        out.status = Status::ok;
        out.message.clear();
    }

    void validate(Track& track, const Sample& sample) {
        const auto& config = track.entries.front();
        if (sample.size < config.minimum || !sample.duration) invalid(sample.offset, "empty or short MP4 audio sample");
        if (sample.size > Limits::max_box_bytes)
            fail(Issue::unsupported, sample.offset, "MP4 audio sample exceeds packet limit");
        media_extent(media, sample, "audio");
        if (!track.samples.empty()) {
            const auto& previous = track.samples.back();
            if (sample.offset < previous.offset + previous.size)
                invalid(sample.offset, "overlapping or out-of-order MP4 audio samples");
        }
        // Plain mlpa samples may pack several AUs. The TrueHD reader
        // checks their timestamps after counting the original coded frames.
        if (config.frames && (!track.truehd || track.fragmented)) {
            const std::int64_t rate = config.rate;
            const auto exact = std::int64_t(config.frames) * track.timescale;
            const auto step = std::int64_t(sample.duration) * rate - exact;
            if (track.shortened || exact < rate || step >= rate)
                invalid(sample.offset, "MP4 audio duration disagrees with its configuration");
            track.phase += step;
            // Both the AU and its cumulative boundary must agree within
            // one tick. A regular track may shorten its very last sample.
            track.shortened = step <= -rate || track.phase <= -rate;
            if (track.phase >= rate || (track.fragmented && track.shortened))
                invalid(sample.offset, "inconsistent MP4 audio clock");
        }
        if (++samples > Limits::max_samples) fail(Issue::unsupported, sample.offset, "too many MP4 audio samples");
    }

    static Packet packet(const Sample& sample) {
        return {.offset = sample.offset, .size = sample.size, .pts = static_cast<std::int64_t>(sample.decode_time),
                .duration = sample.duration, .sync = sample.sync};
    }

    static void initial(Track& track, const std::vector<Box>& table, std::uint64_t) {
        unprotected(table);
        apply_sync_samples(track, table);
    }

    static void fragment(const Track&, const std::vector<Box>& boxes, std::size_t, std::uint64_t) {
        unprotected(boxes);
    }

    void finish(File& file) const {
        if (!file.movie_timescale) invalid(0, "zero movie timescale");
        for (auto& track : file.tracks) {
            auto& out = file.all_tracks[track.index];
            try {
                fragments.verify(track.track_id, track.timescale);
                if (track.samples.empty()) invalid(0, "empty MP4 audio track");
                std::uint64_t elapsed{};
                for (const auto& edit : track.edits) {
                    const bool open = track.fragmented && &edit == &track.edits.back() && edit.media_time >= 0;
                    if (edit.media_time < -1 || (!edit.segment_duration && !open) ||
                        edit.segment_duration > INT64_MAX - elapsed)
                        invalid(0, "invalid MP4 audio edit");
                    elapsed += edit.segment_duration;
                }
                out.packets = std::move(track.samples);
                out.edits = std::move(track.edits);
                out.fragmented = track.fragmented;
            } catch (const Failure& failure) {
                failure.report(out);
            }
        }
    }
};
} // namespace

bool recognizes_iso_audio(std::span<const std::uint8_t> prefix) noexcept {
    if (prefix.size() < 8) return false;
    const auto type = read_be<std::uint32_t>(prefix.data() + 4);
    return type == mp4::code("ftyp") || mov_start(type);
}

bool recognizes_iso_audio(std::uint64_t size, const ReadAt& read) {
    try {
        std::uint64_t at = 0;
        for (std::size_t i = 0; i < mp4::max_file_boxes && at < size; ++i) {
            const auto box = mp4::file_box(size, read, at, false);
            if (box.type == mp4::code("ftyp")) return box.size >= 8 && box.size % 4 == 0;
            if (box.type == mp4::code("moov")) return box.size >= 8;
            at = box.body_offset + box.size;
        }
    } catch (const mp4::Failure&) {
        return false;
    }
    return false;
}

AudioFile read_iso_audio(std::uint64_t size, const ReadAt& read) {
    auto index = mp4::read_index<IsoFormat>(size, read, {});
    AudioFile out;
    static_cast<Result&>(out) = std::move(index);
    out.movie_timescale = index.movie_timescale;
    out.track_count = index.track_count;
    for (auto& track : index.all_tracks)
        if (track.handler == "soun") out.tracks.push_back(std::move(track));
    return out;
}
} // namespace ooa::container
