// SPDX-License-Identifier: Apache-2.0
#include "synthesis.hpp"
#include "frame_clock.hpp"
#include "pcm.hpp"

#include <kiss_fft.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace ooa::ac4 {
namespace {
using std::numbers::pi;
static_assert(std::is_same_v<kiss_fft_scalar, double>);

struct FreePlan {
    void operator()(kiss_fft_cfg plan) const noexcept { kiss_fft_free(plan); }
};

// §5.5.3 Table 186. Full and partial blocks at the base sampling frequency.
double window_alpha(std::size_t n) {
    switch (n) {
    case 2048: case 1920: case 1536: return 3.;
    case 1024: case 960: case 768: return 4.;
    case 512: case 480: case 384: return 4.5;
    case 256: case 240: case 192: return 5.;
    case 128: case 120: case 96: return 6.;
    default: throw std::invalid_argument("Unsupported AC-4 transform length");
    }
}

// I0(pi*alpha) cancels in the cumulative ratio. Each term of I0(x)
// follows from the last by (x/2)^2 / k^2.
void make_window(std::span<double> rise, double alpha) {
    const double n = static_cast<double>(rise.size());
    double total = 0;
    for (std::size_t i = 0; i < rise.size(); ++i) {
        const double t = static_cast<double>(i) / n;
        const double quarter_x2 = alpha * alpha * pi * pi * t * (1 - t);
        double kernel = 1, term = 1;
        for (unsigned k = 1; term > std::numeric_limits<double>::epsilon() * kernel; ++k) {
            term *= quarter_x2 / (k * k);
            kernel += term;
        }
        total += kernel;
        rise[i] = total;
    }
    total += 1; // The denominator includes kernel[N] = I0(0).
    for (auto& v : rise) v = std::sqrt(v / total);
}

struct Transform {
    std::unique_ptr<kiss_fft_state, FreePlan> plan;
    std::vector<std::complex<double>> phase;
    std::vector<double> rise;

    explicit Transform(std::size_t n)
        : plan(kiss_fft_alloc(static_cast<int>(n / 2), 1, nullptr, nullptr)), phase(n / 2), rise(n) {
        if (!plan) throw std::bad_alloc();
        for (std::size_t i = 0; i < phase.size(); ++i)
            phase[i] = std::polar(1., pi * (static_cast<double>(i) + .125) / static_cast<double>(n));
        make_window(rise, window_alpha(n));
    }
};
} // namespace

struct Synthesis::State {
    // Each smaller transform halves N. All sizes share the work buffers.
    std::vector<Transform> transforms;
    std::vector<kiss_fft_cpx> input, y;
    std::vector<double> time, overlap;
    std::size_t previous{}; // Transform index, zero selects the full window.

    explicit State(std::size_t full) {
        // Tables 83, 99, 100 and 103. 480 is only valid inside a larger frame.
        if (std::ranges::find(frame_lengths, full) == frame_lengths.end())
            throw std::invalid_argument("Unsupported AC-4 frame length");
        for (auto n = full; n >= 96; n /= 2) transforms.emplace_back(n);
        input.resize(full / 2);
        y.resize(full / 2);
        time.resize(2 * full);
        overlap.resize(full);
    }
};

Synthesis::Synthesis(std::size_t frame_length) : state_(std::make_unique<State>(frame_length)) {}
Synthesis::~Synthesis() = default;
Synthesis::Synthesis(Synthesis&&) noexcept = default;
Synthesis& Synthesis::operator=(Synthesis&&) noexcept = default;

void Synthesis::reset() noexcept {
    std::ranges::fill(state_->overlap, 0.);
    state_->previous = 0;
}

bool Synthesis::process(std::span<const double> spectrum, std::span<float> pcm) {
    auto& [transforms, input, y, time, overlap, previous] = *state_;
    const auto n = spectrum.size();
    const auto full = overlap.size();
    std::size_t current = 0;
    while (current < transforms.size() && (full >> current) != n) ++current;
    if (current == transforms.size() || pcm.size() != n) return false;
    const auto& plan = transforms[current].plan;
    const auto& phase = transforms[current].phase;

    // §5.5.2.2 steps 1–4. The negatives on the two rotations cancel.
    // KISS FFT's inverse is unscaled, so the post-rotation carries 1/N.
    for (std::size_t k = 0; k < n / 2; ++k) {
        const auto z = phase[k] * std::complex<double>{spectrum[n - 1 - 2 * k], spectrum[2 * k]};
        input[k] = {z.real(), z.imag()};
    }
    kiss_fft(plan.get(), input.data(), y.data());
    const double scale = 1. / static_cast<double>(n);
    for (std::size_t k = 0; k < n / 2; ++k) {
        const auto z = phase[k] * std::complex<double>{y[k].r, y[k].i} * scale;
        y[k] = {z.real(), z.imag()};
    }

    // §5.5.2.2 step 5. Keep both halves unwindowed until the adjacent
    // block lengths are known.
    for (std::size_t i = 0; i < n / 4; ++i) {
        time[2 * i] = y[n / 4 + i].i;
        time[2 * i + 1] = -y[n / 4 - 1 - i].r;
        time[n / 2 + 2 * i] = y[i].r;
        time[n / 2 + 2 * i + 1] = -y[n / 2 - 1 - i].i;
        time[n + 2 * i] = y[n / 4 + i].r;
        time[n + 2 * i + 1] = -y[n / 4 - 1 - i].i;
        time[3 * n / 2 + 2 * i] = -y[i].i;
        time[3 * n / 2 + 2 * i + 1] = y[n / 2 - 1 - i].r;
    }

    // Step 6. The shorter window defines the central crossfade. The old
    // signal before it and the new signal after it have unit weight.
    const auto& rise = transforms[std::max(previous, current)].rise;
    const auto width = rise.size();
    const auto start = (full - width) / 2;
    const auto lead = (n - width) / 2;
    for (std::size_t i = 0; i < width; ++i)
        overlap[start + i] = rise[i] * time[lead + i] + rise[width - 1 - i] * overlap[start + i];
    std::copy_n(time.begin() + lead + width, lead, overlap.begin() + start + width);
    for (std::size_t i = 0; i < n; ++i)
        pcm[i] = pcm_sample(overlap[i], PcmOverflow::synthesis);
    const auto skip = (full - n) / 2;
    // Source and destination can overlap when N is less than F/3.
    for (std::size_t i = 0; i < skip; ++i) overlap[i] = overlap[n + i];
    std::copy_n(time.begin() + n, n, overlap.begin() + skip);
    previous = current;
    return true;
}

} // namespace ooa::ac4
