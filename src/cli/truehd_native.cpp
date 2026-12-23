// SPDX-License-Identifier: Apache-2.0
#include "truehd_container.hpp"
#include "truehd_timing.hpp"
#include "../container/reader.hpp"

#include <fstream>

namespace {
using ooa::time::Base;
using ooa::time::Round;
using ooa::time::rescale;

std::uint64_t input_size(std::ifstream& input) {
    const std::streamoff size = input.tellg();
    if (size < 0) throw std::runtime_error("cannot open TrueHD container");
    return static_cast<std::uint64_t>(size);
}
} // namespace

bool TruehdContainer::recognizes(std::istream& input) {
    return ooa::container::Reader::recognizes(input);
}

struct cli::TimedAudioInput::State : cli::timing::Playback {
    std::ifstream input;
    ooa::container::Reader reader;
    ooa::container::AudioTrack track;
    Base clock{};
    std::int64_t tick_ns{}, delay_ticks{}, packet_pos{}, media_ticks{};
    std::size_t next_packet{};
    std::vector<std::uint8_t> buffer;

    State(const std::filesystem::path& path, std::optional<unsigned> stream, std::optional<unsigned> selection)
        : input(path, std::ios::binary | std::ios::ate), reader(input, input_size(input)),
          track(std::move(reader.select(stream, {ooa::container::Codec::truehd}))) {
        const auto rate = static_cast<int>(track.sample_rate);
        audio_clock = {{1, rate}, timing::truehd_rate(rate).frames_per_au, "TrueHD"};
        tick_ns = static_cast<std::int64_t>(reader.file->timestamp_scale_ns);
        if (tick_ns) {
            // Keep the original tick for continuity checks and --segment.
            // The PCM crop uses the precise delay, independent of PTS rounding.
            const auto unit = std::gcd(tick_ns, track.timescale);
            if (tick_ns / unit > INT32_MAX) throw std::runtime_error("Matroska timestamp scale exceeds time base");
            clock = {static_cast<int>(tick_ns / unit), static_cast<int>(track.timescale / unit)};
            const auto delay = static_cast<std::int64_t>(track.codec_delay_ns);
            delay_ticks = rescale(delay, 1, tick_ns, Round::nearest);
            timeline.windows.front().media.begin = ooa::time::samples_from_ns(delay, rate);
            if (selection) segment.emplace(*selection);
        } else {
            if (selection) throw std::runtime_error("TrueHD segments require Matroska");
            clock = {1, static_cast<int>(track.timescale)};
            if (!track.fragmented && track.media_duration) {
                const auto& last = track.packets.back();
                const auto end = static_cast<std::uint64_t>(*last.pts) + last.duration;
                media_ticks = static_cast<std::int64_t>(std::min(track.media_duration, end));
            }
            movie_edits(reader.file->movie_timescale);
        }
        reader.file.reset();
    }

    void movie_edits(std::uint32_t movie_clock) {
        if (track.edits.empty()) return;
        // delay_moov uses a single (0, 0) edit for the full fragmented track.
        const auto& first = track.edits.front();
        if (track.edits.size() == 1 && !first.segment_duration && !first.media_time) return;
        timing::MovieEdits plan{timeline, clock, movie_clock, audio_clock.pcm, true};
        if (std::ranges::any_of(track.edits, [](auto& e) { return e.media_time == -1; })) plan.elapsed = 0;
        timeline.windows.clear();
        for (const auto& edit : track.edits) {
            const bool open = !edit.segment_duration;
            if (open && !plan.elapsed) throw std::runtime_error("expected a positive-duration MP4 media edit");
            plan.add(static_cast<std::uint64_t>(edit.media_time), edit.segment_duration, edit.media_time == -1, open);
        }
        if (timeline.windows.empty()) throw std::runtime_error("MP4 edits select no PCM samples");
    }

    void check_movie_sample(const ooa::container::Packet& packet, std::int64_t end) {
        if (track.fragmented) {
            // The fragment index validates trun durations against one AU.
            if (packet_frames != audio_clock.frames_per_au)
                throw std::runtime_error("expected one full TrueHD AU per fragmented MP4 sample");
            return;
        }
        // Unfragmented samples may group several AUs. Check cumulative
        // endpoints to preserve fractional ticks. Only the last may be short.
        const auto ticks = *packet.pts + static_cast<std::int64_t>(packet.duration);
        const auto pcm = audio_clock.pcm;
        if (ticks > rescale(end, pcm, clock, Round::up) ||
            (next_packet < track.packets.size() && ticks < rescale(end, pcm, clock, Round::down)))
            throw std::runtime_error("discontinuous MP4 TrueHD timeline");
        set_media_duration(media_ticks, clock, end);
    }

    // A Matroska Block stores the laces back to back. Validate the AU
    // boundaries of each lace, then queue a single cut on the whole Block.
    bool read_block() {
        if (next_packet == track.packets.size()) return false;
        const auto& first = track.packets[next_packet];
        const auto packets = std::span(track.packets).subspan(next_packet, first.lace_count);
        packet_pos = static_cast<std::int64_t>(tick_ns ? first.block_offset : first.offset);
        buffer.clear();
        packet_frames = 0;
        for (const auto& packet : packets) {
            const auto begin = buffer.size();
            const auto bytes = std::uint64_t{packet.size} + track.packet_prefix.size();
            if (bytes > (64u << 20) - begin) throw std::runtime_error("TrueHD Block exceeds 64 MiB");
            reader.packet(track, packet, buffer, true);
            const auto payload = std::span(buffer).subspan(begin);
            if (tick_ns && !begin) {
                // Recover the encoded Block timestamp before converting the
                // track delay once. Later laces have no timestamp of their own.
                const auto stamp = *first.pts + static_cast<std::int64_t>(track.codec_delay_ns);
                if (!check_block_clock(payload, packet_pos, stamp / tick_ns - delay_ticks, clock)) return false;
            }
            packet_frames += timing::truehd_samples(payload, audio_clock.pcm.den);
        }
        next_packet += packets.size();
        const auto end = position + packet_frames;
        if (!tick_ns) check_movie_sample(first, end);
        if (segment) segment->next_clock = static_cast<std::uint16_t>(segment->next_clock + packet_frames);
        if (!segment || !segment->skip) {
            const auto trim = ooa::time::samples_from_ns(first.discard_padding_ns, audio_clock.pcm.den);
            if (trim < -packet_frames || trim > packet_frames)
                throw std::runtime_error("Matroska DiscardPadding exceeds Block sample count");
            const auto begin = trim < 0 ? position - trim : position;
            const auto last = trim > 0 ? end - trim : std::min(end, audible_end);
            append(end - cover(position, begin, last), false);
        }
        position = end;
        return true;
    }
};

TruehdContainer::TruehdContainer(const std::filesystem::path& path, std::optional<unsigned> stream,
                                 std::optional<unsigned> segment)
    : TimedAudioInput(std::make_unique<State>(path, stream, segment)) {}

TruehdContainer::~TruehdContainer() = default;

std::optional<std::int64_t> TruehdContainer::segment_pts() const {
    return state_->segment ? state_->segment->pts : std::nullopt;
}

std::uint64_t TruehdContainer::leading_silence() const { return state_->timeline.windows.front().silence_before; }

std::uint64_t TruehdContainer::remaining_silence() const {
    return state_->timeline.silence - state_->silence_taken;
}

namespace cli {
TimedAudioInput::TimedAudioInput(std::unique_ptr<State> state) : state_(std::move(state)) {}
TimedAudioInput::~TimedAudioInput() = default;
unsigned TimedAudioInput::stream_index() const { return state_->track.index; }
bool TimedAudioInput::matroska() const { return state_->tick_ns != 0; }
std::pair<int, int> TimedAudioInput::time_base() const { return {state_->clock.num, state_->clock.den}; }

std::int64_t TimedAudioInput::packet_position() const {
    if (!state_->track.packet_prefix.empty())
        throw std::runtime_error("random access requires unmodified Matroska frame bytes");
    return state_->packet_pos;
}

std::int64_t TimedAudioInput::packet_samples() const { return state_->packet_frames; }
std::int64_t TimedAudioInput::media_position() const { return state_->position; }
std::vector<std::int64_t> TimedAudioInput::replay_starts() const { return state_->replay_starts(); }
bool TimedAudioInput::pass_done() const { return state_->pass_done(); }

void TimedAudioInput::replay(std::int64_t from, std::int64_t frontier, unsigned delay) {
    state_->replay(from, frontier, delay);
}

std::span<const std::uint8_t> TimedAudioInput::next() {
    auto& state = *state_;
    if (state.ended) return {};
    do {
        if (!state.read_block()) {
            state.ended = true;
            if (state.position < state.timeline.minimum_frames)
                throw std::runtime_error("MP4 edit extends past the audio track");
            if (state.segment && !state.segment->pts) throw std::runtime_error("TrueHD segment not found");
            return {};
        }
    } while (state.segment && state.segment->skip);
    return state.buffer;
}

AudioSlice TimedAudioInput::take(unsigned frames) { return state_->take(frames); }
} // namespace cli
