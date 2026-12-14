// SPDX-License-Identifier: Apache-2.0
#include "truehd_container.hpp"
#include "media.hpp"

extern "C" {
#include <libavutil/intreadwrite.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <cstdarg>
#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
constexpr int rate = 48000;
constexpr AVRational pcm{1, rate};

// In these single-input executables FFmpeg can report a truncated Matroska
// Block as an error, discard it during resync, then return clean EOF. Keep
// the error severity for the demux thread as well as the original diagnostic.
struct DemuxErrors {
    static inline thread_local bool failed{};
    DemuxErrors() {
        failed = false;
        av_log_set_callback([](void* ctx, int level, const char* fmt, std::va_list args) {
            if (level <= AV_LOG_ERROR) failed = true;
            av_log_default_callback(ctx, level, fmt, args);
        });
    }
    ~DemuxErrors() { av_log_set_callback(av_log_default_callback); }
};

bool truehd(const AVCodecParameters& codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO && codec.codec_id == AV_CODEC_ID_TRUEHD;
}

// At 48 kHz each AU occupies 40 slots on the coded clock. The decoder
// validates the payload and emits only the valid prefix of a terminating AU.
std::int64_t packet_samples(const AVPacket& packet) {
    std::span<const std::uint8_t> bytes(packet.data, static_cast<std::size_t>(packet.size));
    std::int64_t count = 0;
    while (!bytes.empty()) {
        const auto length = bytes.size() < 2 ? 0u : 2u * (AV_RB16(bytes.data()) & 0xfffu);
        if (length < 8 || length > bytes.size())
            throw std::runtime_error("expected complete TrueHD AUs in each container packet");
        count += 40;
        bytes = bytes.subspan(length);
    }
    return count;
}

// FFmpeg's MOV edit-list processing can omit whole AUs at either end and
// rewrite timestamps of discarded samples. Keep its full demuxed track and
// verify original edit and fragment boundaries against the demuxed packets.
struct Box {
    std::ifstream& input;
    std::int64_t begin, end;

    std::uint64_t field(unsigned offset, unsigned width) const {
        if (end - begin < offset + width) throw std::runtime_error("truncated MP4 field");
        std::uint8_t bytes[8];
        if (!input.seekg(begin + offset).read(reinterpret_cast<char*>(bytes), width))
            throw std::runtime_error("MP4 read error");
        if (width == 1) return bytes[0];
        if (width == 2) return AV_RB16(bytes);
        if (width == 3) return AV_RB24(bytes);
        return width == 4 ? AV_RB32(bytes) : AV_RB64(bytes);
    }

    std::optional<Box> next(const char (&kind)[5], bool immediate = false) {
        while (begin < end) {
            auto size = field(0, 4);
            const auto type = field(4, 4);
            const auto header = size == 1 ? 16u : 8u;
            if (size == 1) size = field(8, 8);
            const auto remaining = static_cast<std::uint64_t>(end - begin);
            if (!size && header == 8) size = remaining;
            if (size < header || size > remaining)
                throw std::runtime_error("invalid MP4 box size");
            const auto body = begin + header;
            begin += static_cast<std::int64_t>(size);
            if (type == AV_RB32(kind)) return Box{input, body, begin};
            if (immediate) break;
        }
        return {};
    }

    Box take(const char (&kind)[5]) {
        const auto child = next(kind, true);
        if (!child) throw std::runtime_error(std::string("expected fragmented MP4 box ") + kind);
        return *child;
    }

    bool starts_with(const char (&kind)[5]) const {
        return begin != end && field(4, 4) == AV_RB32(kind);
    }

    unsigned time_width(unsigned allowed_flags = 0x00ffffff) const {
        const auto header = field(0, 4);
        if (header & ~(0x01000000u | allowed_flags))
            throw std::runtime_error("unsupported MP4 time field version or flags");
        return header >> 24 ? 8 : 4;
    }
};

struct FragmentRun {
    std::int64_t next_byte, end;
    std::uint64_t remaining;
};

struct Window {
    std::int64_t begin = 0, end = INT64_MAX;
    std::optional<std::deque<FragmentRun>> fragment_runs{};
};

struct FragmentTrack {
    std::uint64_t description, duration, size; // trex defaults
    bool selected;
    struct Entry {
        std::uint64_t moof, traf, time;
    };
    std::vector<Entry> entries{};
    bool has_tfra{};
    std::optional<Box> references{};
    std::int64_t reference_offset{};
};
using FragmentTracks = std::map<std::uint64_t, FragmentTrack>;

FragmentTrack& fragment_track(FragmentTracks& tracks, const Box& box) {
    const auto found = tracks.find(box.field(4, 4));
    if (found == tracks.end()) throw std::runtime_error("unknown MP4 fragment track");
    return found->second;
}

struct RunDefaults {
    std::int64_t base;
    std::uint64_t duration, size;
    bool selected;
};

RunDefaults run_defaults(Box header, const FragmentTrack& track, std::int64_t moof, std::int64_t implicit) {
    const auto flags = header.field(0, 4);
    if (flags & ~0x02003bULL) throw std::runtime_error("unsupported MP4 track fragment flags");
    const auto base = flags & 1 ? header.field(8, 8) :
                      static_cast<std::uint64_t>(flags & 0x020000 ? moof : implicit);
    unsigned cursor = flags & 1 ? 16 : 8;
    const auto description = flags & 2 ? header.field(cursor, 4) : track.description;
    if (flags & 2) cursor += 4;
    const auto duration = flags & 8 ? header.field(cursor, 4) : track.duration;
    if (flags & 8) cursor += 4;
    const auto size = flags & 16 ? header.field(cursor, 4) : track.size;
    if (flags & 16) cursor += 4;
    if (flags & 32) cursor += 4;
    if (header.end - header.begin != cursor || base > INT64_MAX || (track.selected && description != 1))
        throw std::runtime_error("invalid MP4 track fragment header");
    return {static_cast<std::int64_t>(base), duration, size, track.selected};
}

// FFmpeg expands the sample table into packets for the selected track.
// Discarded tracks still occupy ranges of the shared mdat.
FragmentRun media_run(Box run, const RunDefaults& defaults, const Box& media, std::int64_t previous_end) {
    const auto fields = run.field(0, 4);
    const auto count = run.field(4, 4);
    const auto offset = fields & 1 ? static_cast<std::int32_t>(run.field(8, 4)) : 0;
    const auto bytes = 4u * static_cast<unsigned>(std::popcount(fields & 0xf00));
    const auto prefix = 8u + (fields & 1 ? 4u : 0u) + (fields & 4 ? 4u : 0u);
    if (!count || (fields & ~0x01000f05ULL) || (previous_end && !(fields & 1)) ||
        offset < std::max(previous_end, media.begin) - defaults.base || offset >= media.end - defaults.base ||
        static_cast<std::uint64_t>(run.end - run.begin) != prefix + count * bytes)
        throw std::runtime_error("invalid MP4 fragment run");
    const auto begin = defaults.base + offset;
    if (defaults.selected && !(fields & 0x100) && defaults.duration != 40)
        throw std::runtime_error("invalid fragmented TrueHD sample duration");

    std::uint64_t length = count * defaults.size;
    const bool durations = fields & 0x100, sizes = fields & 0x200;
    if (sizes || (defaults.selected && durations)) {
        // Read the variable-size rows sequentially. One seek per sample would
        // make long 1200-AU/s tracks disproportionately expensive to open.
        if (sizes) length = 0;
        run.input.seekg(run.begin + prefix);
        std::uint8_t row[16];
        for (std::uint64_t i = 0; i < count; ++i) {
            if (!run.input.read(reinterpret_cast<char*>(row), bytes))
                throw std::runtime_error("truncated MP4 fragment run");
            if (defaults.selected && durations && AV_RB32(row) != 40)
                throw std::runtime_error("invalid fragmented TrueHD sample duration");
            if (sizes) {
                const auto size = AV_RB32(row + (durations ? 4 : 0));
                if (!size) throw std::runtime_error("empty MP4 fragment sample");
                length += size;
            }
        }
    }
    if (!length || length > static_cast<std::uint64_t>(media.end - begin))
        throw std::runtime_error("MP4 run outside fragment payload");
    return {begin, begin + static_cast<std::int64_t>(length), count};
}

// A local sidx or a file-wide sidx can both describe successive moof/mdat
// pairs. The first offset is relative to the end of this particular sidx.
void segment_index(Box index, FragmentTracks& tracks, std::uint64_t time) {
    auto& track = fragment_track(tracks, index);
    const auto width = index.time_width(0);
    const auto scale = index.field(8, 4);
    const auto start = index.field(12, width);
    const auto offset = index.field(12 + width, width);
    const auto count = index.field(12 + 2 * width, 4);
    index.begin += 16 + 2 * width;
    if (track.references || !scale || !count || count > UINT16_MAX ||
        count * 12 != static_cast<std::uint64_t>(index.end - index.begin) ||
        offset > static_cast<std::uint64_t>(INT64_MAX - index.end) ||
        (track.selected && (scale != rate || start != time)))
        throw std::runtime_error("invalid MP4 segment index");
    // Sparse companion tracks may skip audio-only fragments. Their
    // navigation offsets do not describe the selected stream. Validate
    // all shared mdat extents independently from the actual trun tables.
    if (!track.selected) return;
    track.references.emplace(index);
    track.reference_offset = index.end + static_cast<std::int64_t>(offset);
}

void check_segment(FragmentTrack& track, std::int64_t moof, std::int64_t end,
                   std::uint64_t count) {
    if (!track.references) return;
    auto& row = *track.references;
    const auto size = row.field(0, 4);
    if (moof != track.reference_offset || (size & 0x80000000) ||
        size != static_cast<std::uint64_t>(end - moof) || row.field(4, 4) != count * 40)
        throw std::runtime_error("MP4 segment index disagrees with media");
    track.reference_offset = end;
    row.begin += 12;
    if (row.begin == row.end) track.references.reset();
}

void random_access_index(Box data, FragmentTracks& tracks, const FragmentTrack& audio) {
    const auto size = static_cast<std::uint64_t>(data.end - data.begin);
    auto index = data.take("mfra");
    while (index.starts_with("tfra")) {
        auto table = index.take("tfra");
        auto& track = fragment_track(tracks, table);
        const auto width = table.time_width(0);
        const auto lengths = static_cast<unsigned>(table.field(8, 4));
        const auto traf = 1 + ((lengths >> 4) & 3);
        const auto trun = 1 + ((lengths >> 2) & 3);
        const auto sample = 1 + (lengths & 3);
        const auto stride = 2 * width + traf + trun + sample;
        const auto count = table.field(12, 4);
        if (track.has_tfra || lengths > 63 || count != track.entries.size() ||
            count * stride + 16 != static_cast<std::uint64_t>(table.end - table.begin))
            throw std::runtime_error("invalid MP4 fragment index table");
        track.has_tfra = true;
        table.begin += 16;
        for (const auto& entry : track.entries) {
            // FFmpeg writes traf number 1 even for later tracks in a shared
            // moof. Bind by tfra track ID, absolute moof offset and audio time.
            const auto number = table.field(2 * width, traf);
            if ((track.selected && table.field(0, width) != entry.time) ||
                table.field(width, width) != entry.moof || (number != 1 && number != entry.traf) ||
                table.field(2 * width + traf, trun) != 1 || table.field(2 * width + traf + trun, sample) != 1)
                throw std::runtime_error("MP4 fragment index disagrees with media");
            table.begin += stride;
        }
    }
    const auto footer = index.take("mfro");
    if (!audio.has_tfra || data.begin != data.end || index.begin != index.end ||
        footer.end - footer.begin != 8 || footer.field(0, 4) || footer.field(4, 4) != size)
        throw std::runtime_error("invalid MP4 fragment index footer");
}

std::deque<FragmentRun> fragment_index(Box data, Box extensions, const AVStream& stream,
                                       const std::set<std::uint64_t>& track_ids) {
    if (stream.time_base.num != 1 || stream.time_base.den != rate)
        throw std::runtime_error("fragmented TrueHD requires a 48 kHz media clock");
    FragmentTracks tracks;
    const auto selected = static_cast<unsigned>(stream.id);
    while (auto defaults = extensions.next("trex")) {
        const auto id = defaults->field(4, 4);
        FragmentTrack track{defaults->field(8, 4), defaults->field(12, 4),
                            defaults->field(16, 4), id == selected};
        if (!track_ids.contains(id) || defaults->end - defaults->begin != 24 ||
            defaults->field(0, 4) || !tracks.emplace(id, std::move(track)).second)
            throw std::runtime_error("invalid MP4 fragment track defaults");
    }
    const auto found = tracks.find(selected);
    if (found == tracks.end()) throw std::runtime_error("missing TrueHD fragment defaults");
    const auto& audio = found->second;
    std::deque<FragmentRun> audio_runs;
    std::vector<FragmentRun> ranges;
    std::uint64_t time = 0, sequence = 1;
    while (data.begin != data.end && !data.starts_with("mfra")) {
        while (data.starts_with("sidx")) segment_index(data.take("sidx"), tracks, time);
        const auto start = data.begin;
        auto moof = data.take("moof");
        auto media = data.take("mdat");
        const auto head = moof.take("mfhd");
        if (head.end - head.begin != 8 || head.field(0, 4) || head.field(4, 4) != sequence++)
            throw std::runtime_error("discontinuous MP4 fragment sequence");
        ranges.clear();
        std::int64_t implicit = start;
        std::uint64_t number = 0;
        while (moof.begin != moof.end) {
            auto part = moof.take("traf");
            const auto header = part.take("tfhd");
            auto& track = fragment_track(tracks, header);
            const auto defaults = run_defaults(header, track, start, implicit);
            const auto clock = part.take("tfdt");
            const auto width = clock.time_width(0);
            if (clock.end - clock.begin != 4 + width) throw std::runtime_error("invalid MP4 fragment clock");
            const auto timestamp = clock.field(4, width);
            const auto offset = static_cast<std::uint64_t>(start);
            if (!track.entries.empty() && track.entries.back().moof == offset)
                throw std::runtime_error("duplicate track in MP4 fragment");
            track.entries.push_back({offset, ++number, timestamp});
            std::uint64_t count = 0;
            do {
                const auto run = media_run(part.take("trun"), defaults, media, count ? implicit : 0);
                implicit = run.end;
                count += run.remaining;
                ranges.push_back(run);
                if (track.selected) audio_runs.push_back(run);
            } while (part.begin != part.end);
            if (track.selected) {
                if (timestamp != time || count > (INT64_MAX - time) / 40)
                    throw std::runtime_error("invalid MP4 fragment decode time or sample count");
                time += count * 40;
            }
            check_segment(track, start, media.end, count);
        }
        // trun order follows each track's timeline. File order can interleave
        // several tracks, but each mdat byte must belong to exactly one run.
        std::ranges::sort(ranges, {}, &FragmentRun::next_byte);
        for (const auto& range : ranges) {
            if (range.next_byte != media.begin) throw std::runtime_error("gap or overlap in MP4 fragment payload");
            media.begin = range.end;
        }
        if (!number || media.begin != media.end) throw std::runtime_error("unclaimed MP4 fragment payload");
    }
    if (audio_runs.empty()) throw std::runtime_error("missing TrueHD fragments");
    for (const auto& [id, track] : tracks)
        if (track.references) throw std::runtime_error("incomplete MP4 segment index");
    if (data.begin != data.end) random_access_index(data, tracks, audio);
    return audio_runs;
}

Window movie_window(const char* path, const AVStream& stream) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    Box data{file, 0, file.tellg()};
    auto movie = data.next("moov");
    if (!movie) throw std::runtime_error("missing MP4 movie");
    const auto header = Box(*movie).next("mvhd");
    if (!header) throw std::runtime_error("missing MP4 movie header");
    const auto clock = header->field(4 + 2 * header->time_width(), 4);
    if (!clock) throw std::runtime_error("invalid MP4 movie timescale");
    const auto extensions = Box(*movie).next("mvex");
    std::optional<Box> track;
    std::set<std::uint64_t> track_ids;
    while (auto candidate = movie->next("trak")) {
        const auto tkhd = Box(*candidate).next("tkhd");
        if (!tkhd) continue;
        const auto id = tkhd->field(4 + 2 * tkhd->time_width(), 4);
        if (extensions && (!id || !track_ids.insert(id).second))
            throw std::runtime_error("invalid fragmented MP4 track ID");
        if (id != static_cast<unsigned>(stream.id)) continue;
        if (track) throw std::runtime_error("ambiguous MP4 track ID");
        track.emplace(*candidate);
    }
    if (!track) throw std::runtime_error("missing MP4 track header");
    Window window;
    if (extensions) window.fragment_runs = fragment_index(data, *extensions, stream, track_ids);
    auto edits = track->next("edts");
    if (!edits) return window;
    const auto list = edits->next("elst");
    if (!list || list->field(4, 4) != 1 || edits->next("elst") || track->next("edts"))
        throw std::runtime_error("expected a single MP4 media edit");
    const auto width = list->time_width();
    const auto duration = list->field(8, width);
    const auto start = list->field(8 + width, width);
    const auto speed = list->field(8 + 2 * width, 4);
    // delay_moov writes a zero-length placeholder before the first moof.
    if (extensions && !duration && !start && speed == 65536) return window;
    if (!duration || duration > INT64_MAX || (start >> (width * 8 - 1)) || speed != 65536)
        throw std::runtime_error("expected a positive-duration, unit-rate MP4 media edit");
    // media_time uses the track timescale, segment_duration the movie
    // timescale. Retain sample instants in [start, start + duration).
    const auto first = av_rescale_q_rnd(static_cast<std::int64_t>(start), stream.time_base, pcm, AV_ROUND_UP);
    const auto length = av_rescale_rnd(static_cast<std::int64_t>(duration), rate,
                                       static_cast<std::int64_t>(clock), AV_ROUND_UP);
    if (first < 0 || length < 0 || length > INT64_MAX - first)
        throw std::runtime_error("MP4 edit exceeds PCM sample clock");
    // ceil(x + y) falls one below ceil(x) + ceil(y) when both have
    // fractions and the fractions sum to at most one. Compare exactly
    // with 32-bit clock denominators, without multiplying large timestamps.
    const auto scale = static_cast<std::uint64_t>(stream.time_base.den);
    const auto num = static_cast<std::uint64_t>(stream.time_base.num);
    const auto a = ((start % scale) * num % scale) * rate % scale;
    const auto b = (duration % clock) * rate % clock;
    const bool overlap = a && b && a * clock <= (clock - b) * scale;
    window.begin = first;
    window.end = first + length - overlap;
    return window;
}
} // namespace

bool TruehdContainer::recognizes(std::istream& input) {
    const auto state = input.rdstate();
    const auto start = input.tellg();
    if (start < 0) {
        input.clear(state);
        return false;
    }
    std::array<std::uint8_t, 2048 + AVPROBE_PADDING_SIZE> bytes{};
    input.read(reinterpret_cast<char*>(bytes.data()), 2048);
    const int size = static_cast<int>(input.gcount());
    input.clear();
    if (!input.seekg(start)) throw std::runtime_error("cannot rewind TrueHD input");
    AVProbeData probe{"", bytes.data(), size, nullptr};
    const auto* format = av_probe_input_format(&probe, 1);
    if (!format) return false;
    const std::string_view name(format->name);
    return name == "matroska,webm" || name.starts_with("mov,");
}

struct TruehdContainer::State {
    cli::InputFile input;
    cli::Packet packet = cli::make_packet();
    std::optional<DemuxErrors> errors;
    Window window;
    std::int64_t position{};
    std::int64_t last_block{-1}, anchor_pts{AV_NOPTS_VALUE}, anchor_sample{};
    struct Run {
        std::int64_t frames;
        bool keep;
    };
    std::deque<Run> pending;

    State(const char* path, std::optional<unsigned> stream_index)
        : input(path, stream_index, {"TrueHD", truehd, packet_samples, true}) {
        const auto& stream = input.stream();
        const auto& codec = *stream.codecpar;
        if (codec.sample_rate != rate) throw std::runtime_error("expected a 48 kHz TrueHD track");
        input.discard_other_streams();
        if (input.mov() && codec.codec_tag == MKTAG('m', 'l', 'p', 'a')) {
            window = movie_window(path, stream);
        } else if (input.matroska()) {
            // CodecDelay is track-wide. Block DiscardPadding is independent.
            if (codec.initial_padding < 0) throw std::runtime_error("invalid Matroska CodecDelay");
            window.begin = codec.initial_padding;
            // FFmpeg skips unselected tracks before parsing their lacing.
            errors.emplace();
        } else {
            throw std::runtime_error("expected Matroska A_TRUEHD or MP4 mlpa");
        }
    }

    void append(std::int64_t count, bool keep) {
        if (!count) return;
        if (!pending.empty() && pending.back().keep == keep) pending.back().frames += count;
        else pending.push_back({count, keep});
    }

    void check_block_clock() {
        // A Block timestamp applies to the first lace. Two quantized
        // timestamps can differ by one tick from the coded sample interval.
        if (packet->pos == last_block) return;
        last_block = packet->pos;
        if (packet->pts == AV_NOPTS_VALUE) return;
        if (anchor_pts == AV_NOPTS_VALUE) {
            anchor_pts = packet->pts;
            anchor_sample = position;
            return;
        }
        const auto elapsed = av_sat_sub64(packet->pts, anchor_pts);
        const auto clock = input.stream().time_base;
        const auto samples = position - anchor_sample;
        if (av_compare_ts(av_sat_add64(elapsed, 1), clock, samples, pcm) < 0 ||
            av_compare_ts(av_sat_sub64(elapsed, 1), clock, samples, pcm) > 0)
            throw std::runtime_error("discontinuous Matroska TrueHD timeline at byte " +
                                     std::to_string(packet->pos));
    }

    void check_fragment(std::int64_t count) {
        auto& runs = *window.fragment_runs;
        if (runs.empty() || count != 40 || packet->duration != 40 || (packet->flags & AV_PKT_FLAG_DISCARD))
            throw std::runtime_error("expected one 40-sample TrueHD AU per fragmented MP4 sample");
        auto& part = runs.front();
        if (packet->pos != part.next_byte || packet->size > part.end - part.next_byte)
            throw std::runtime_error("MP4 packet outside its fragment");
        part.next_byte += packet->size;
        if (!--part.remaining) {
            if (part.next_byte != part.end) throw std::runtime_error("incomplete MP4 fragment payload");
            runs.pop_front();
        }
    }

    void cuts(const cli::PacketSamples& samples) {
        const auto count = samples.count;
        if (position > INT64_MAX - count) throw std::runtime_error("TrueHD sample clock overflow");
        if (input.mov()) {
            const auto& stream = input.stream();
            const auto clock = stream.time_base;
            if (packet->pts != packet->dts ||
                packet->pts < av_rescale_q_rnd(position, pcm, clock, AV_ROUND_DOWN) ||
                packet->pts > av_rescale_q_rnd(position, pcm, clock, AV_ROUND_UP))
                throw std::runtime_error("discontinuous MP4 TrueHD timeline");
            if (window.fragment_runs) {
                check_fragment(count);
            } else if (stream.duration > 0 &&
                       stream.duration < av_rescale_q_rnd(position + count, pcm, clock, AV_ROUND_DOWN)) {
                // Use absolute boundaries. A 10 kHz clock alternates 8- and
                // 9-tick durations even when all AUs contain 40 samples.
                window.end = std::min(window.end, av_rescale_q_rnd(stream.duration, clock, pcm, AV_ROUND_UP));
            }
        } else check_block_clock();
        const auto leading = std::max(samples.block_leading, window.begin - position);
        const auto end = std::min(count - samples.block_trailing, window.end - position);
        if (leading >= end || (packet->flags & AV_PKT_FLAG_DISCARD)) {
            append(count, false);
        } else {
            append(leading, false);
            append(end - leading, true);
            append(count - end, false);
        }
        position += count;
    }
};

TruehdContainer::TruehdContainer(const char* path, std::optional<unsigned> stream_index)
    : state_(std::make_unique<State>(path, stream_index)) {}

TruehdContainer::~TruehdContainer() = default;

unsigned TruehdContainer::stream_index() const {
    return static_cast<unsigned>(state_->input.stream().index);
}

bool TruehdContainer::matroska() const {
    return state_->input.matroska();
}

std::int64_t TruehdContainer::packet_position() const {
    return state_->packet->pos;
}

std::span<const std::uint8_t> TruehdContainer::next() {
    auto& state = *state_;
    cli::PacketSamples samples;
    const auto read = state.input.read(state.packet.get(), samples);
    if (state.errors && DemuxErrors::failed) throw std::runtime_error("TrueHD container demux error");
    if (!read) {
        if (state.window.fragment_runs && !state.window.fragment_runs->empty())
            throw std::runtime_error("missing MP4 fragment samples");
        state.errors.reset();
        return {};
    }
    state.cuts(samples);
    return {state.packet->data, static_cast<std::size_t>(state.packet->size)};
}

TruehdSlice TruehdContainer::take(unsigned frames) {
    auto& pending = state_->pending;
    if (pending.empty()) throw std::runtime_error("PCM exceeds TrueHD container timeline");
    auto& run = pending.front();
    const auto count = static_cast<unsigned>(std::min<std::int64_t>(frames, run.frames));
    const auto keep = run.keep;
    run.frames -= count;
    if (!run.frames) pending.pop_front();
    return {count, keep};
}
