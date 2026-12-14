// SPDX-License-Identifier: Apache-2.0
#include "truehd_container.hpp"
#include "media.hpp"

extern "C" {
#include <libavutil/intreadwrite.h>
}

#include <algorithm>
#include <array>
#include <cstdarg>
#include <deque>
#include <fstream>
#include <stdexcept>
#include <string_view>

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
// read just the original movie clock and selected track's edit interval.
struct Box {
    std::ifstream& input;
    std::int64_t begin, end;

    std::uint64_t field(unsigned offset, unsigned width) const {
        if (end - begin < offset + width) throw std::runtime_error("truncated MP4 field");
        std::uint8_t bytes[8];
        if (!input.seekg(begin + offset).read(reinterpret_cast<char*>(bytes), width))
            throw std::runtime_error("MP4 read error");
        if (width == 1) return bytes[0];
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

    unsigned time_width() const {
        const auto version = field(0, 1);
        if (version > 1) throw std::runtime_error("unsupported MP4 time field version");
        return version == 1 ? 8 : 4;
    }
};

struct Fragment {
    std::int64_t next_byte, end;
    std::uint64_t remaining;
};

struct Window {
    std::int64_t begin = 0, end = INT64_MAX;
    std::optional<std::deque<Fragment>> fragments{};
};

// Local, finalized single-track files. Require one tfra entry per fragment
// so a clean EOF after a whole but incomplete prefix cannot pass as the tail.
std::deque<Fragment> fragment_index(Box data, const AVStream& stream) {
    if (stream.time_base.num != 1 || stream.time_base.den != rate)
        throw std::runtime_error("fragmented TrueHD requires a 48 kHz media clock");
    const Box footer{data.input, data.end - 16, data.end};
    if (footer.field(0, 4) != 16 || footer.field(4, 4) != AV_RB32("mfro"))
        throw std::runtime_error("fragmented MP4 requires a complete mfra index with mfro footer");
    const auto size = static_cast<std::int64_t>(footer.field(12, 4));
    if (size > data.end - data.begin) throw std::runtime_error("invalid MP4 fragment index size");
    auto index = Box{data.input, data.end - size, data.end}.take("mfra");
    data.end -= size;
    auto table = index.take("tfra");
    if (index.begin != footer.begin || index.end != footer.end ||
        table.field(0, 4) != 0x01000000 || table.field(4, 4) != static_cast<unsigned>(stream.id) ||
        table.field(8, 4) != 0)
        throw std::runtime_error("expected a single version-1 TrueHD fragment index");
    const auto entries = table.field(12, 4);
    table.begin += 16;
    if (!entries || entries * 19 != static_cast<std::uint64_t>(table.end - table.begin))
        throw std::runtime_error("invalid MP4 fragment index length");
    std::deque<Fragment> fragments;
    std::uint64_t time = 0;
    for (std::uint64_t number = 1; number <= entries; ++number, table.begin += 19) {
        // Two 64-bit fields, followed by one-byte traf/trun/sample numbers.
        if (table.field(0, 8) != time || table.field(8, 8) != static_cast<std::uint64_t>(data.begin) ||
            table.field(16, 1) != 1 || table.field(17, 1) != 1 || table.field(18, 1) != 1)
            throw std::runtime_error("MP4 fragment index disagrees with media");
        auto moof = data.take("moof");
        auto media = data.take("mdat");
        if (moof.take("mfhd").field(4, 4) != number)
            throw std::runtime_error("discontinuous MP4 fragment sequence");
        auto track = moof.take("traf");
        const auto id = track.take("tfhd").field(4, 4);
        const auto clock = track.take("tfdt");
        const auto count = track.take("trun").field(4, 4);
        if (moof.begin != moof.end || track.begin != track.end || id != static_cast<unsigned>(stream.id))
            throw std::runtime_error("expected one TrueHD run per MP4 fragment");
        if (clock.field(4, clock.time_width()) != time || !count || count > (UINT64_MAX - time) / 40)
            throw std::runtime_error("invalid MP4 fragment decode time or sample count");
        time += count * 40;
        fragments.push_back({media.begin, media.end, count});
    }
    if (data.begin != data.end) throw std::runtime_error("unindexed MP4 media");
    return fragments;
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
    const bool fragmented = Box(*movie).next("mvex").has_value();
    std::optional<Box> track;
    while (auto candidate = movie->next("trak")) {
        const auto id = Box(*candidate).next("tkhd");
        if (!id || id->field(4 + 2 * id->time_width(), 4) != static_cast<unsigned>(stream.id)) {
            if (fragmented) throw std::runtime_error("expected single-track fragmented MP4");
            continue;
        }
        if (track) throw std::runtime_error("ambiguous MP4 track ID");
        track.emplace(*candidate);
    }
    if (!track) throw std::runtime_error("missing MP4 track header");
    Window window;
    if (fragmented) window.fragments = fragment_index(data, stream);
    auto edits = track->next("edts");
    if (!edits) return window;
    const auto list = edits->next("elst");
    if (!list || list->field(4, 4) != 1 || edits->next("elst") || track->next("edts"))
        throw std::runtime_error("expected a single MP4 media edit");
    const auto width = list->time_width();
    const auto duration = list->field(8, width);
    const auto start = list->field(8 + width, width);
    const auto speed = list->field(8 + 2 * width, 4);
    if (fragmented) {
        // delay_moov writes a zero-length placeholder before the first moof.
        if (duration || start || speed != 65536) throw std::runtime_error("unsupported fragmented MP4 edit");
        return window;
    }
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
    return {first, first + length - overlap};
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
        auto& fragments = *window.fragments;
        if (fragments.empty() || count != 40 || packet->duration != 40 || (packet->flags & AV_PKT_FLAG_DISCARD))
            throw std::runtime_error("expected one 40-sample TrueHD AU per fragmented MP4 sample");
        auto& part = fragments.front();
        if (packet->pos != part.next_byte || packet->size > part.end - part.next_byte)
            throw std::runtime_error("MP4 packet outside its fragment");
        part.next_byte += packet->size;
        if (!--part.remaining) {
            if (part.next_byte != part.end) throw std::runtime_error("incomplete MP4 fragment payload");
            fragments.pop_front();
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
            if (window.fragments) {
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

std::span<const std::uint8_t> TruehdContainer::next() {
    auto& state = *state_;
    cli::PacketSamples samples;
    const auto read = state.input.read(state.packet.get(), samples);
    if (state.errors && DemuxErrors::failed) throw std::runtime_error("TrueHD container demux error");
    if (!read) {
        if (state.window.fragments && !state.window.fragments->empty())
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
