// SPDX-License-Identifier: Apache-2.0
#pragma once

extern "C" {
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace cli {
struct Window {
    std::int64_t begin, end;
};

// Keep the sample instants in [start, start + duration) for each edit.
inline Window edit_window(std::uint64_t start, std::uint64_t duration, AVRational media,
                          std::uint64_t clock, AVRational pcm, std::int64_t* minimum_frames = nullptr) {
    const auto first = av_rescale_q_rnd(static_cast<std::int64_t>(start), media, pcm, AV_ROUND_UP);
    const auto length = av_rescale_rnd(static_cast<std::int64_t>(duration), pcm.den,
                                       static_cast<std::int64_t>(clock), AV_ROUND_UP);
    // ceil(x + y) falls one below ceil(x) + ceil(y) when both have
    // fractions and the fractions sum to at most one. Compare exactly
    // with 32-bit clock denominators, without multiplying large timestamps.
    const auto scale = static_cast<std::uint64_t>(media.den);
    const auto num = static_cast<std::uint64_t>(media.num);
    const auto rate = static_cast<unsigned>(pcm.den);
    const auto a = ((start % scale) * num % scale) * rate % scale;
    const auto b = (duration % clock) * rate % clock;
    const bool adjust = a && b && a * clock <= (clock - b) * scale;
    if (first < 0 || length < 0 || length - adjust > INT64_MAX - first)
        throw std::runtime_error("MP4 edit exceeds PCM sample clock");
    const auto end = first + (length - adjust);
    if (minimum_frames) {
        // A muxer can round the duration up to a whole movie tick. The
        // track must extend strictly past (start + duration - one tick).
        // Express the fractional endpoint and one tick over scale * clock.
        const auto denominator = scale * clock;
        const auto fraction = (a * clock + b * scale) % denominator;
        const auto rounding = fraction ? denominator - fraction : 0;
        const auto slack = static_cast<std::int64_t>((rounding + rate * scale - 1) / denominator);
        *minimum_frames = std::max(first + (first < end), end - slack);
    }
    return {first, end};
}

// In a list with empty edits the movie clock places every edit.
// The edit [movie_start, movie_start + duration) covers output frames
// [ceil(movie_start * rate / clock), ceil((movie_start + duration) * rate / clock)).
// The original media endpoint and its one-tick tolerance depend on the
// fractional media start. edit_window checks them on the source clock.
inline std::int64_t movie_frames(std::uint64_t movie_start, std::uint64_t duration,
                                 std::uint64_t clock, AVRational pcm) {
    if (duration > INT64_MAX - movie_start)
        throw std::runtime_error("MP4 edit exceeds movie clock");
    const auto rate = static_cast<std::int64_t>(pcm.den);
    const auto ticks = static_cast<std::int64_t>(clock);
    const auto end_ticks = static_cast<std::int64_t>(movie_start + duration);
    const auto begin = av_rescale_rnd(static_cast<std::int64_t>(movie_start), rate, ticks, AV_ROUND_UP);
    const auto end = av_rescale_rnd(end_ticks, rate, ticks, AV_ROUND_UP);
    if (begin < 0 || end < begin) throw std::runtime_error("MP4 edit exceeds PCM sample clock");
    return end - begin;
}

} // namespace cli
