// SPDX-License-Identifier: Apache-2.0
#include "truehd_container.hpp"
#include "truehd_timing.hpp"
#include "matroska_timing.hpp"
#include "../container/matroska_audio.hpp"
#include "../container/mp4_index.hpp"
#include "../container/reader.hpp"

#include <array>
#include <deque>
#include <fstream>

namespace {
using ooa::container::Codec;
using ooa::container::Reader;
using ooa::container::ReadError;
using ooa::container::Status;
using ooa::time::Base;
using ooa::time::Round;
using ooa::time::rescale;

std::uint64_t input_size(std::ifstream& input) {
    const std::streamoff size = input.tellg();
    if (size < 0) throw std::runtime_error("cannot open audio container");
    return static_cast<std::uint64_t>(size);
}
} // namespace

struct cli::TimedAudioInput::State : cli::timing::Playback {
    std::ifstream input;
    Reader reader;
    ooa::container::AudioTrack track;
    CountPacket count_dts;
    std::optional<MatroskaClock> mkv;
    Base clock{};
    std::int64_t media_ticks{};
    std::size_t next_packet{}, cursor{};
    std::vector<std::uint8_t> buffer;
    std::array<std::int64_t, 256> lace_frames{}; // Matroska stores count - 1 in one byte.
    timing::TruehdFramer framer;
    // TrueHD reassembly. units holds the AUs last handed out, followed by
    // the first bytes of an AU that continues in a later packet.
    std::vector<std::uint8_t> units;
    std::size_t carried{};
    std::uint64_t delivered_bytes{}, packets{};
    std::int64_t delivered{};
    std::optional<std::deque<TruehdContainer::AuSource>> sources;

    State(const std::filesystem::path& path, std::optional<unsigned> stream, std::optional<unsigned> selection,
          const ResolveClock& resolve = {}, CountPacket count = {})
        : input(path, std::ios::binary | std::ios::ate), reader(input, input_size(input)),
          track(std::move(reader.select(stream, {resolve ? Codec::dts : Codec::truehd}))),
          count_dts(std::move(count)) {
        const auto tick_ns = reader.file->timestamp_scale_ns;
        const auto movie_clock = reader.file->movie_timescale;
        reader.file.reset();
        if (resolve) {
            // The selected DTS programme may have a different clock from
            // the first asset. Keep this packet for the first next().
            reader.packet(track, track.packets.front(), buffer);
            const auto au = resolve(buffer, track, !tick_ns);
            audio_clock = {{1, static_cast<int>(au.rate)}, au.frames, "DTS-HD"};
        } else {
            const auto rate = static_cast<int>(track.sample_rate);
            audio_clock = {{1, rate}, timing::truehd_rate(rate).frames_per_au, "TrueHD"};
        }
        if (tick_ns) {
            mkv.emplace(tick_ns, track.codec_delay_ns);
            clock = mkv->base();
            const auto delay = static_cast<std::int64_t>(track.codec_delay_ns);
            timeline.windows.front().media.begin = ooa::time::samples_from_ns(delay, audio_clock.pcm.den);
            if (selection) segment.emplace(*selection);
        } else {
            if (selection) throw std::runtime_error("TrueHD segments require Matroska");
            clock = {1, static_cast<int>(track.timescale)};
            if (!track.fragmented) {
                const auto& last = track.packets.back();
                const auto end = static_cast<std::uint64_t>(*last.pts) + last.duration;
                media_ticks = static_cast<std::int64_t>(track.media_duration ? std::min(track.media_duration, end) : end);
            }
            try {
                movie_edits(movie_clock);
            } catch (const std::runtime_error& e) {
                throw ReadError(Status::invalid_data, e.what());
            }
        }
    }

    void movie_edits(std::uint32_t movie_clock) {
        if (track.edits.empty()) return;
        // A single (0, 0) edit represents the full fragmented track.
        const auto& first = track.edits.front();
        if (track.edits.size() == 1 && !first.segment_duration && !first.media_time) return;
        const bool truehd = track.codec == Codec::truehd;
        timing::MovieEdits plan{timeline, clock, movie_clock, audio_clock.pcm, truehd};
        if (truehd && std::ranges::any_of(track.edits, [](auto& e) { return e.media_time == -1; }))
            plan.elapsed = 0;
        timeline.windows.clear();
        std::uint64_t earliest_start{};
        for (const auto& edit : track.edits) {
            const bool open = !edit.segment_duration;
            const bool silent = edit.media_time == -1;
            if ((open || silent) && !plan.elapsed)
                throw std::runtime_error("expected a positive-duration MP4 media edit");
            const auto start = static_cast<std::uint64_t>(edit.media_time);
            if (!truehd) {
                // DTS plays forward once. Check overlap on the media grid,
                // including intervals shorter than one decoded PCM sample.
                if (start < earliest_start) throw std::runtime_error("overlapping or out-of-order MP4 media edits");
                if (&edit != &track.edits.back()) {
                    const auto ticks = rescale(static_cast<std::int64_t>(edit.segment_duration),
                                               clock.den, movie_clock, Round::up);
                    if (ticks < 0) throw std::runtime_error("MP4 edit exceeds media clock");
                    earliest_start = start + static_cast<std::uint64_t>(ticks);
                }
            }
            plan.add(start, edit.segment_duration, silent, open);
        }
        if (timeline.windows.empty()) throw std::runtime_error("MP4 edits select no PCM samples");
    }

    void check_movie_sample(const ooa::container::Packet& packet, std::int64_t frames, std::int64_t end) {
        // The native index validates fragment extents and continuity.
        // Check actual AU counts and fractional endpoints on the PCM grid.
        const auto pcm = audio_clock.pcm;
        if (track.fragmented) {
            if (frames != audio_clock.frames_per_au || (!count_dts && !framer.aligned()))
                throw ReadError(Status::invalid_data, "expected one full " + audio_clock.codec +
                                " AU per fragmented MP4 sample", packet.offset);
            // The index checks individual durations and cumulative phase
            // from dmlp or ddts. Legacy dtse and mp4a rely on the coded AU.
            if (!track.decoder_config.empty() && track.sample_entry != "mp4a") return;
            const auto duration = static_cast<std::int64_t>(packet.duration);
            const auto floor = rescale(frames, pcm, clock, Round::down);
            if (!floor || duration < floor || duration > rescale(frames, pcm, clock, Round::up))
                throw ReadError(Status::invalid_data, "invalid fragmented DTS-HD sample duration", packet.offset);
        }
        const auto ticks = *packet.pts + static_cast<std::int64_t>(packet.duration);
        const bool allow_short = !track.fragmented && next_packet + 1 == track.packets.size();
        if (ticks > rescale(end, pcm, clock, Round::up) ||
            (!allow_short && ticks < rescale(end, pcm, clock, Round::down)))
            throw ReadError(Status::invalid_data, "discontinuous MP4 " + audio_clock.codec + " timeline", packet.offset);
        if (!track.fragmented) set_media_duration(media_ticks, clock, end);
    }

    // Count each lace in order. A TrueHD AU belongs to the lace that holds its
    // first byte. The whole Block contributes one timestamp and one PCM crop.
    bool read_block(const ooa::container::Packet& first) {
        const auto packets = std::span(track.packets).subspan(next_packet, first.lace_count);
        const auto pos = static_cast<std::int64_t>(mkv ? first.block_offset : first.offset);
        std::int64_t frames{};
        cursor = 0;
        for (const auto& packet : packets) {
            const auto begin = packet.lace_index ? buffer.size() : 0;
            const auto bytes = std::uint64_t{packet.size} + track.packet_prefix.size();
            if (begin && bytes > ooa::container::matroska::packet_byte_limit - begin)
                throw ReadError(Status::unsupported, audio_clock.codec + " Block exceeds 64 MiB", first.block_offset);
            if (next_packet || packet.lace_index || !count_dts)
                reader.packet(track, packet, buffer, packet.lace_index != 0);
            const auto payload = std::span(buffer).subspan(begin);
            if (mkv && !packet.lace_index &&
                !check_block_clock(payload, pos, mkv->pts(*first.pts), clock, count_dts || framer.aligned()))
                return false;
            const auto rate = audio_clock.pcm.den;
            const AuClock au{static_cast<unsigned>(rate), audio_clock.frames_per_au};
            const auto count = count_dts ? count_dts(payload, pos, au, track.fragmented)
                                         : framer.count(payload, rate, packet.offset);
            lace_frames[packet.lace_index] = count;
            frames += count;
        }
        if (position > INT64_MAX - frames) throw ReadError(Status::unsupported, audio_clock.codec + " sample clock overflow", first.offset);
        const auto end = position + frames;
        if (!mkv) check_movie_sample(first, frames, end);
        if (segment) segment->next_clock = static_cast<std::uint16_t>(segment->next_clock + frames);
        if (!segment || !segment->skip) {
            const auto trim = ooa::time::samples_from_ns(first.discard_padding_ns, audio_clock.pcm.den);
            if (trim < -frames || trim > frames)
                throw ReadError(Status::invalid_data, "Matroska DiscardPadding exceeds Block sample count", first.block_offset);
            const auto begin = trim < 0 ? position - trim : position;
            const auto last = trim > 0 ? end - trim : std::min(end, audible_end);
            append(end - cover(position, begin, last), false);
        }
        return true;
    }

    std::span<const std::uint8_t> read_packet() {
        while (next_packet < track.packets.size()) {
            const auto& packet = track.packets[next_packet];
            if (!packet.lace_index && !read_block(packet)) break;
            ++next_packet;
            packet_frames = lace_frames[packet.lace_index];
            position += packet_frames;
            if (segment && segment->skip) continue;
            const auto bytes = track.packet_prefix.size() + packet.size;
            const auto payload = std::span(buffer).subspan(cursor, bytes);
            cursor += bytes;
            return payload;
        }
        ended = true;
        if (!count_dts) framer.finish();
        if (position < timeline.minimum_frames) throw ReadError(Status::invalid_data, "MP4 edit extends past the audio track");
        if (segment && !segment->pts) throw std::runtime_error("TrueHD segment not found");
        return {};
    }

    const ooa::container::Packet& current() const { return track.packets[next_packet - 1]; }
};

TruehdContainer::TruehdContainer(const std::filesystem::path& path, std::optional<unsigned> stream,
                                 std::optional<unsigned> segment)
    : TimedAudioInput(std::make_unique<State>(path, stream, segment)) {}

TruehdContainer::~TruehdContainer() = default;

std::optional<std::int64_t> TruehdContainer::segment_pts() const {
    return state_->segment ? state_->segment->pts : std::nullopt;
}

std::span<const std::uint8_t> TruehdContainer::next(const PacketSink& sink) {
    auto& s = *state_;
    // The carried head of an AU begins the next delivery.
    s.units.erase(s.units.begin(), s.units.end() - static_cast<std::ptrdiff_t>(s.carried));
    std::size_t cursor = 0; // Start of the first incomplete AU.
    std::int64_t complete = 0;
    for (;;) {
        const auto packet = TimedAudioInput::next();
        // The packet counter has verified that the last AU completed.
        if (packet.empty()) return {};
        if (sink) sink(packet_file_offset(), packet.size());
        const auto begin = s.units.size();
        s.units.insert(s.units.end(), packet.begin(), packet.end());
        for (;;) {
            if (s.sources && cursor >= begin)
                s.sources->push_back({s.delivered_bytes + cursor, s.packets, cursor - begin,
                                      packet_position(), packet_pts()});
            const auto left = s.units.size() - cursor;
            if (left < 2) break;
            const auto length = 2u * (ooa::read_be<std::uint16_t>(s.units.data() + cursor) & 0xfffu);
            if (length < 8) throw ReadError(Status::invalid_data, "invalid TrueHD AU length");
            if (length > left) break;
            cursor += length;
            ++complete;
        }
        ++s.packets;
        if (complete) break;
    }
    s.carried = s.units.size() - cursor;
    s.delivered += complete * s.audio_clock.frames_per_au;
    s.delivered_bytes += cursor;
    return std::span(s.units).first(cursor);
}

std::int64_t TruehdContainer::delivered_position() const { return state_->delivered; }

void TruehdContainer::track_sources() { state_->sources.emplace(); }

std::optional<TruehdContainer::AuSource> TruehdContainer::source(std::uint64_t elementary) {
    auto& sources = state_->sources.value();
    while (!sources.empty() && sources.front().elementary < elementary) sources.pop_front();
    if (sources.empty() || sources.front().elementary != elementary) return {};
    const auto found = sources.front();
    sources.pop_front();
    return found;
}

std::uint64_t TruehdContainer::leading_silence() const { return state_->timeline.windows.front().silence_before; }

std::uint64_t TruehdContainer::remaining_silence() const {
    return state_->timeline.silence - state_->silence_taken;
}

namespace cli {
std::pair<std::int64_t, std::int64_t> movie_metadata_range(std::ifstream& file, std::int64_t bytes) {
    const ooa::mp4::ReadAt read = [&](std::uint64_t offset, std::span<std::uint8_t> data) {
        return bool(file.seekg(static_cast<std::streamoff>(offset)).read(
            reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size())));
    };
    const auto size = static_cast<std::uint64_t>(bytes);
    try {
        for (std::uint64_t at = 0; at < size;) {
            const auto box = ooa::mp4::file_box(size, read, at, false);
            at = box.body_offset + box.size;
            if (box.type == ooa::mp4::code("moov"))
                return {static_cast<std::int64_t>(box.body_offset), static_cast<std::int64_t>(at)};
        }
    } catch (const ooa::mp4::Failure& error) {
        throw std::runtime_error(error.message);
    }
    throw std::runtime_error("missing MP4 movie");
}

bool TimedAudioInput::recognizes(std::istream& input) { return Reader::recognizes(input); }

TimedAudioInput::TimedAudioInput(const std::filesystem::path& path, std::optional<unsigned> stream,
                                 const ResolveClock& resolve, CountPacket count)
    : TimedAudioInput(std::make_unique<State>(path, stream, std::nullopt, resolve, std::move(count))) {}

TimedAudioInput::TimedAudioInput(std::unique_ptr<State> state) : state_(std::move(state)) {}
TimedAudioInput::~TimedAudioInput() = default;
unsigned TimedAudioInput::stream_index() const { return state_->track.index; }
unsigned TimedAudioInput::sample_rate() const { return static_cast<unsigned>(state_->audio_clock.pcm.den); }
unsigned TimedAudioInput::container_sample_rate() const { return state_->track.sample_rate; }
bool TimedAudioInput::matroska() const { return state_->mkv.has_value(); }
std::pair<int, int> TimedAudioInput::time_base() const { return {state_->clock.num, state_->clock.den}; }

std::int64_t TimedAudioInput::packet_position() const {
    const auto& packet = state_->current();
    return static_cast<std::int64_t>(matroska() ? packet.block_offset : packet.offset);
}

std::optional<std::int64_t> TimedAudioInput::packet_pts() const {
    if (state_->mkv) return state_->mkv->lace_time(state_->track, state_->next_packet - 1).pts;
    return state_->current().pts;
}

std::uint64_t TimedAudioInput::packet_file_offset() const {
    if (!state_->track.packet_prefix.empty())
        throw ReadError(Status::unsupported, "random access requires unmodified Matroska frame bytes",
                        state_->current().offset);
    return state_->current().offset;
}

std::int64_t TimedAudioInput::packet_samples() const { return state_->packet_frames; }
std::int64_t TimedAudioInput::media_position() const { return state_->position; }
std::vector<std::int64_t> TimedAudioInput::replay_starts() const { return state_->replay_starts(); }
bool TimedAudioInput::pass_done() const { return state_->pass_done(); }

void TimedAudioInput::replay(std::int64_t from, std::int64_t frontier, unsigned delay) {
    state_->replay(from, frontier, delay);
}

std::span<const std::uint8_t> TimedAudioInput::next() {
    if (state_->ended) return {};
    return state_->read_packet();
}

AudioSlice TimedAudioInput::take(unsigned frames) { return state_->take(frames); }
} // namespace cli
