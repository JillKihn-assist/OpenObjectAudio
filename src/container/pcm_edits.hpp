// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "coded_audio_track.hpp"
#include "edit_window.hpp"

#include <utility>

namespace ooa::mp4 {

// Map each decoded interval to all of its destinations. Even when edits
// replay media the decoder visits each AU only once, in coding order.
class PcmEdits {
    struct Cut {
        Window media;
        std::int64_t destination;
    };
    std::vector<Cut> cuts_;
    std::size_t done_{};
    std::int64_t source_{}, frames_{}, silence_{};
    bool trailing_{};

public:
    template<class Config>
    PcmEdits(const AudioTrack<Config>& track, std::uint32_t clock, unsigned rate, std::int64_t available) {
        const auto origin = track.samples.front().decode_time;
        const auto& last = track.samples.back();
        const auto end = last.decode_time + last.duration;
        const auto sample_time = [rate](std::uint64_t ticks, std::uint32_t scale) -> SampleTime {
            const auto fraction = (ticks % scale) * rate;
            const auto tail = (fraction + scale - 1) / scale;
            if (ticks / scale > (INT64_MAX / sizeof(float) - tail) / rate)
                throw std::runtime_error("MP4 edit exceeds PCM sample clock");
            const auto frames = ticks / scale * rate + tail;
            return {static_cast<std::int64_t>(frames), fraction % scale, scale};
        };
        // MPEG-H may round the final PCM endpoint in either direction
        // even above the PCM rate. AC-4 uses an integral timescale ratio
        // and its frame clock can extend past the last decoded point.
        const bool rounded = track.timescale % rate != 0;
        const bool gaps = std::ranges::any_of(track.edits, [](auto& e) { return e.media_time == -1; });
        std::uint64_t elapsed = 0;
        std::int64_t previous = 0;
        for (const auto& edit : track.edits) {
            const auto length = edit.segment_duration;
            const bool open = track.fragmented && &edit == &track.edits.back() && !length && edit.media_time >= 0;
            if ((!length && !open) || edit.media_time < -1 || length > INT64_MAX - elapsed)
                throw std::runtime_error("invalid MP4 movie edit");
            // With empty edits the cumulative movie clock also determines
            // the lengths of the intervening media runs.
            elapsed += length;
            const auto next = gaps ? sample_time(elapsed, clock).ceiling : 0;
            // A rounded-up media run can finish short of its movie tick.
            // With gaps, preserve the scheduled start of the following run.
            const auto destination = gaps ? previous : frames_;
            const auto span = next - previous;
            previous = next;
            if (edit.media_time == -1) {
                trailing_ = trailing_ || next > frames_;
                silence_ += span;
                frames_ = next;
                continue;
            }
            // A single (0, 0) in a fragmented movie is an identity edit.
            const bool identity = open && track.edits.size() == 1 && !edit.media_time;
            const auto absolute = identity ? origin : static_cast<std::uint64_t>(edit.media_time);
            if (absolute < origin || (!rounded && absolute >= end))
                throw std::runtime_error("MP4 edit starts outside the track");
            const auto ticks = absolute - origin;
            const auto start = sample_time(ticks, track.timescale);
            const auto first = start.ceiling;
            // Remaining source duration as whole samples and a fraction
            // over the media timescale. A fractional tail may hold no point.
            const auto [whole, fraction] = [&]() -> std::pair<std::int64_t, std::uint64_t> {
                if (rounded)
                    return {available - first, start.remainder ? track.timescale - start.remainder : 0};
                const auto remaining = sample_time(end - absolute, track.timescale);
                return {remaining.ceiling - (remaining.remainder != 0), remaining.remainder};
            }();
            if (whole < 0 || (!whole && !fraction)) throw std::runtime_error("MP4 edit starts outside the track");
            Window media{first, available};
            if (!open) {
                // The source must extend strictly past the preceding movie
                // tick. Each fractional cross product fits in 64 bits.
                const auto lower = sample_time(length - 1, clock);
                const auto requested = lower.ceiling - (lower.remainder != 0);
                if (requested > whole ||
                    (requested == whole && lower.remainder * track.timescale >= fraction * clock))
                    throw std::runtime_error("MP4 edit exceeds track duration");
                media = edit_interval(start, sample_time(length, clock), rate);
                media.end = std::min(available, gaps ? first + span : media.end);
            }
            // A valid sub-sample interval can contain no decoded point.
            if (media.begin >= media.end) continue;
            const auto count = media.end - first;
            if (count > INT64_MAX - destination) throw std::runtime_error("MP4 edit exceeds PCM sample clock");
            cuts_.push_back({media, destination});
            trailing_ = false;
            frames_ = destination + count;
        }
        if (cuts_.empty()) throw std::runtime_error("MP4 edits select no media");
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
        if (done_ != cuts_.size()) throw std::runtime_error("MP4 edit exceeds decoded audio");
        return frames_;
    }
    [[nodiscard]] bool trailing() const { return trailing_; }
    [[nodiscard]] std::int64_t silence() const { return silence_; }
};

} // namespace ooa::mp4
