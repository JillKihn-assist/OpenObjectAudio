// SPDX-License-Identifier: Apache-2.0
#include "../src/cli/mp4_edits.hpp"

#include <stdexcept>

namespace {
using namespace ooa::time;
constexpr Base pcm{1, 48000};
constexpr Base media{1, 90000};

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void boundaries() {
    // The 90 kHz start and duration each straddle a 48 kHz sample boundary.
    // Rounding their sum independently avoids counting the same sample twice.
    const auto window = cli::edit_window(631, 2, media, 90000, pcm);
    check(window.begin == 337 && window.end == 338, "fractional edit endpoint");
    check(cli::movie_frames(2, 1, 90000, pcm) == 0, "sub-sample edit between movie ticks");
    check(rescale(-1, media, pcm, Round::down) == -1 && rescale(-1, media, pcm, Round::up) == 0,
          "negative timestamp across zero");
    check(samples_from_ns(31249, 48000) == 1 && samples_from_ns(-31249, 48000) == -1 &&
          samples_from_ns(31250, 48000) == 2 && samples_from_ns(-31250, 48000) == -2,
          "signed Matroska padding at a half-sample");
    check(compare_samples(74, media, 40, pcm) < 0 && compare_samples(75, media, 40, pcm) == 0 &&
          compare_samples(76, media, 40, pcm) > 0, "one tick either side of a TrueHD AU");
}

void long_timelines() {
    // 48000/90000 = 8/15. INT64_MAX divided by 15 leaves seven ticks.
    constexpr auto lower = INT64_MAX / 15 * 8 + 3;
    check(rescale(INT64_MAX, media, pcm, Round::down) == lower &&
          rescale(INT64_MAX, media, pcm, Round::up) == lower + 1, "wide product with a fractional sample");
    check(compare_samples(INT64_MAX, media, lower, pcm) > 0 &&
          compare_samples(INT64_MAX, media, lower + 1, pcm) < 0, "exact comparison past double precision");
    check(rescale(INT64_MAX, pcm, media, Round::up) == INT64_MIN &&
          compare_samples(INT64_MAX, pcm, INT64_MAX, media) > 0, "conversion overflows but order is known");
    check(rescale(INT64_MAX, INT64_MAX - 1, INT64_MAX, Round::up) == INT64_MAX - 1,
          "wide numerator and denominator");
    check(saturating_add(INT64_MAX, 1) == INT64_MAX && saturating_add(INT64_MIN, -1) == INT64_MIN &&
          saturating_sub(0, INT64_MIN) == INT64_MAX && saturating_sub(INT64_MIN, 1) == INT64_MIN &&
          saturating_sub(-1, INT64_MIN) == INT64_MAX, "timestamp clamps");
    try {
        (void)cli::movie_frames(0, INT64_MAX, 1, pcm);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("MP4 movie endpoint exceeds sample clock");
}
} // namespace

int main() {
    boundaries();
    long_timelines();
}
