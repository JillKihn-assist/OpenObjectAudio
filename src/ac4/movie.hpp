// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mp4.hpp"
#include "frame_clock.hpp"
#include "../container/edit_window.hpp"

#include <cstdlib>

namespace ooa::ac4 {

// Repeated edits need their destination positions before the first write.
// Only fractional frame rates have a sequence-dependent number of samples.
// Read just the timing prefix there, leaving synthesis on a single pass.
inline std::int64_t movie_samples(const Mp4Track& track, const ReadAt& read) {
    const auto& config = track.entries.front();
    const auto step = track.timescale / config.sample_rate;
    const auto index = config.frame_rate_index;
    if (index != 3 && index != 8 && index != 11)
        return static_cast<std::int64_t>(track.samples.size()) * track.samples.front().duration;
    FrameClock coded;
    std::int64_t total = 0, ticks = 0;
    for (const auto& sample : track.samples) {
        std::array<std::uint8_t, 3> prefix;
        if (sample.size < prefix.size() || !read(sample.offset, prefix))
            throw std::runtime_error("cannot read AC-4 timing at byte " + std::to_string(sample.offset));
        BitReader bits(prefix);
        Ac4Frame frame;
        if (!read_timing(bits, frame).empty() || frame.frame_rate_index != index)
            throw std::runtime_error("invalid AC-4 timing at byte " + std::to_string(sample.offset));
        total += coded.advance(frame).samples;
        ticks += sample.duration;
        if (std::abs(ticks - total * step) > step)
            throw std::runtime_error("AC-4 movie clock diverges from decoded samples at byte " +
                                     std::to_string(sample.offset));
    }
    return total;
}

// Map each decoded interval to all of its destinations. Even when edits
// replay media the decoder visits each AU only once, in coding order.
class Movie {
    struct Cut {
        mp4::Window media;
        std::int64_t destination;
    };
    std::vector<Cut> cuts_;
    std::size_t done_{};
    std::int64_t source_{}, frames_{}, silence_{}, trailing_{};

public:
    Movie(const Mp4Track& track, std::uint32_t clock, std::int64_t available) {
        const auto rate = track.entries.front().sample_rate;
        const auto origin = track.samples.front().decode_time;
        const auto& last = track.samples.back();
        const auto end = last.decode_time + last.duration;
        // Table E.1 admits exactly one or five media ticks per PCM frame.
        const auto step = track.timescale / rate;
        const auto movie_time = [=](std::uint64_t ticks) -> mp4::SampleTime {
            const auto fraction = (ticks % clock) * rate;
            const auto tail = (fraction + clock - 1) / clock;
            if (ticks / clock > (INT64_MAX / sizeof(float) - tail) / rate)
                throw std::runtime_error("MP4 edit exceeds PCM sample clock");
            const auto frames = ticks / clock * rate + tail;
            return {static_cast<std::int64_t>(frames), fraction % clock, clock};
        };
        const bool gaps = std::ranges::any_of(track.edits, [](auto& e) { return e.media_time == -1; });
        std::uint64_t elapsed = 0;
        std::int64_t previous = 0;
        for (const auto& edit : track.edits) {
            const auto length = edit.segment_duration;
            const bool open = track.fragmented && &edit == &track.edits.back() && !length && edit.media_time >= 0;
            if ((!length && !open) || edit.media_time < -1 || length > INT64_MAX - elapsed)
                throw std::runtime_error("invalid AC-4 movie edit");
            // With empty edits the cumulative movie clock also determines
            // the lengths of the intervening media runs.
            elapsed += length;
            const auto next = gaps ? movie_time(elapsed).ceiling : 0;
            const auto span = next - previous;
            previous = next;
            if (edit.media_time == -1) {
                trailing_ += span;
                silence_ += span;
                frames_ += span;
                continue;
            }
            // A single (0, 0) in a fragmented movie is an identity edit.
            const bool identity = open && track.edits.size() == 1 && !edit.media_time;
            const auto absolute = identity ? origin : static_cast<std::uint64_t>(edit.media_time);
            if (absolute < origin || absolute >= end)
                throw std::runtime_error("AC-4 edit starts outside the track");
            const auto ticks = absolute - origin;
            const auto first = static_cast<std::int64_t>(ticks / step + (ticks % step != 0));
            mp4::Window media{first, available};
            if (!open) {
                // The requested endpoint may be rounded up by the muxer
                // to a movie tick. Compare in the original media clock
                // before clipping the last fractional AU to its true PCM.
                const auto remaining = end - absolute;
                const auto whole = (length - 1) / clock;
                if (whole > remaining / track.timescale ||
                    (whole == remaining / track.timescale &&
                     (length - 1) % clock * track.timescale >= remaining % track.timescale * clock))
                    throw std::runtime_error("AC-4 edit exceeds track duration");
                media = mp4::edit_interval({first, ticks % step, step}, movie_time(length), rate);
                media.end = std::min(available, gaps ? first + span : media.end);
            }
            // A valid sub-sample interval can contain no decoded point.
            if (media.begin >= media.end) continue;
            cuts_.push_back({media, frames_});
            trailing_ = 0;
            frames_ += media.end - first;
        }
        if (cuts_.empty()) throw std::runtime_error("AC-4 edits select no media");
        std::ranges::sort(cuts_, {}, [](const Cut& cut) { return cut.media.begin; });
    }

    // The prefix before done_ contains only finished cuts. Swapping a
    // completed cut with one already visited keeps future starts ordered.
    void write(unsigned frames, auto emit) {
        const auto end = source_ + frames;
        for (auto i = done_; i < cuts_.size() && cuts_[i].media.begin < end; ++i) {
            const auto& [media, dest] = cuts_[i];
            const auto start = std::max(source_, media.begin);
            const auto count = std::min(end, media.end) - start;
            const auto offset = start - media.begin;
            emit(dest + offset, start - source_, count);
            if (media.end <= end) std::swap(cuts_[done_++], cuts_[i]);
        }
        source_ = end;
    }

    [[nodiscard]] std::int64_t finish() const {
        if (done_ != cuts_.size()) throw std::runtime_error("AC-4 edit exceeds decoded audio");
        return frames_;
    }
    [[nodiscard]] bool trailing() const { return trailing_ > 0; }
    [[nodiscard]] std::int64_t silence() const { return silence_; }
};

} // namespace ooa::ac4
