// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../container/edit_window.hpp"
#include "../container/sample_time.hpp"
#include <cstdint>
#include <stdexcept>

namespace cli {
using ooa::mp4::Window;

// Keep the sample instants in [start, start + duration) for each edit.
inline Window edit_window(std::uint64_t start, std::uint64_t duration, ooa::time::Base media,
                          std::uint64_t clock, ooa::time::Base pcm, std::int64_t* minimum_frames = nullptr) {
    const auto first = ooa::time::rescale(static_cast<std::int64_t>(start), media, pcm, ooa::time::Round::up);
    const auto length = ooa::time::rescale(static_cast<std::int64_t>(duration), pcm.den,
                                           static_cast<std::int64_t>(clock), ooa::time::Round::up);
    const auto scale = static_cast<std::uint64_t>(media.den);
    const auto num = static_cast<std::uint64_t>(media.num);
    const auto rate = static_cast<unsigned>(pcm.den);
    const auto a = ((start % scale) * num % scale) * rate % scale;
    const auto b = (duration % clock) * rate % clock;
    return ooa::mp4::edit_interval({first, a, scale}, {length, b, clock}, rate, minimum_frames);
}

// In a list with empty edits the movie clock places every edit.
// The edit [movie_start, movie_start + duration) covers output frames
// [ceil(movie_start * rate / clock), ceil((movie_start + duration) * rate / clock)).
// The original media endpoint and its one-tick tolerance depend on the
// fractional media start. edit_window checks them on the source clock.
inline std::int64_t movie_frames(std::uint64_t movie_start, std::uint64_t duration,
                                 std::uint64_t clock, ooa::time::Base pcm) {
    if (duration > INT64_MAX - movie_start)
        throw std::runtime_error("MP4 edit exceeds movie clock");
    const auto rate = static_cast<std::int64_t>(pcm.den);
    const auto ticks = static_cast<std::int64_t>(clock);
    const auto end_ticks = static_cast<std::int64_t>(movie_start + duration);
    const auto begin = ooa::time::rescale(static_cast<std::int64_t>(movie_start), rate, ticks, ooa::time::Round::up);
    const auto end = ooa::time::rescale(end_ticks, rate, ticks, ooa::time::Round::up);
    if (begin < 0 || end < begin) throw std::runtime_error("MP4 edit exceeds PCM sample clock");
    return end - begin;
}

} // namespace cli
