// SPDX-License-Identifier: Apache-2.0
#include "../src/renderers/hoa_nfc.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <limits>
#include <numbers>
#include <stdexcept>

namespace {

using ooa::detail::HoaNfcFilter;
using Complex = std::complex<long double>;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Setup {
    unsigned rate;
    double reference, playback;
};

// Daniel (2003), eq. 23, evaluated as a complex polynomial in 1/s.
// The ratio uses the bilinear frequency of the digital test tone.
Complex response(unsigned n, Setup setup, long double hz) {
    if (hz == 0) return std::pow(static_cast<long double>(setup.playback) / setup.reference, n);
    if (hz == setup.rate / 2) return 1;
    const Complex s{0, 2 * setup.rate * std::tan(std::numbers::pi_v<long double> * hz / setup.rate)};
    const auto radial = [&](long double radius) {
        const auto t = 343.0L / (2 * radius * s);
        Complex sum = 1, term = 1;
        for (unsigned k = 1; k <= n; ++k) {
            term *= t * (static_cast<long double>((n + k) * (n - k + 1)) / k);
            sum += term;
        }
        return sum;
    };
    return radial(setup.reference) / radial(setup.playback);
}

void impulse_spectra() {
    constexpr Setup cases[]{{8000, 0.25, 0.1}, {44100, 2, 1}, {48000, 1, 2}, {96000, 1.4, 2.7},
                            {384000, 0.1, 0.3}, {8000, 100, 0.1}};
    long double worst{};
    for (const auto setup : cases) {
        const long double rate = setup.rate;
        const std::array hz{0.0L, 5.0L, 30.0L, 80.0L, 250.0L, 1000.0L, 0.41L * rate, rate / 2};
        std::array<Complex, hz.size()> rotation;
        for (unsigned bin = 0; bin < hz.size(); ++bin)
            rotation[bin] = std::polar(1.0L, -2 * std::numbers::pi_v<long double> * hz[bin] / rate);
        for (unsigned n = 1; n <= 7; ++n) {
            auto filter = HoaNfcFilter::create(n, setup.rate, setup.reference, setup.playback).value();
            std::array<Complex, hz.size()> measured{}, phase;
            phase.fill(1);
            // At least 45 time constants of the first-order pole.
            const auto samples = static_cast<unsigned>(std::ceil(45 * rate * setup.playback / 343));
            for (unsigned i = 0; i < samples; ++i) {
                const long double sample = filter.process(i == 0 ? 1.0 : 0.0);
                for (unsigned bin = 0; bin < hz.size(); ++bin) {
                    measured[bin] += sample * phase[bin];
                    phase[bin] *= rotation[bin];
                }
            }
            for (unsigned bin = 0; bin < hz.size(); ++bin) {
                const auto expected = response(n, setup, hz[bin]);
                const auto error = std::abs(measured[bin] - expected) / std::max(1.0L, std::abs(expected));
                if (!(error < 1e-10L)) {
                    std::fprintf(stderr, "order %u, %u Hz, %g m to %g m at %Lg Hz: error %Lg\n",
                                 n, setup.rate, setup.reference, setup.playback, hz[bin], error);
                    throw std::runtime_error("NFC impulse spectrum");
                }
                worst = std::max(worst, error);
            }
        }
    }
    std::printf("NFC complex response, max error / max(1, |H|) = %.4Lg\n", worst);
}

void extremes() {
    // Longest settling time and largest low-frequency boost in the profile.
    auto boost = HoaNfcFilter::create(7, 384000, 0.1, 100).value();
    double step{};
    for (int i = 0; i < 2000000; ++i) step = boost.process(1);
    check(std::abs(step / 1e21 - 1) < 1e-10, "low-frequency boost at maximum radius");

    for (unsigned n = 1; n <= 7; ++n) {
        auto out = HoaNfcFilter::create(n, 48000, 2.5, 1).value();
        auto back = HoaNfcFilter::create(n, 48000, 1, 2.5).value();
        for (unsigned i = 0; i < 12000; ++i) {
            const double x = std::cos(i * 0.004) + std::sin(i * 0.3);
            check(std::abs(back.process(out.process(x)) - x) < 1e-10, "reciprocal radius conversion");
        }
    }
}

void domain_and_identity() {
    for (const auto radius : {0.0, -1.0, 0.099, 100.1, std::numeric_limits<double>::infinity(),
                              std::numeric_limits<double>::quiet_NaN()}) {
        check(!HoaNfcFilter::create(1, 48000, radius, 1), "production radius outside profile");
        check(!HoaNfcFilter::create(1, 48000, 1, radius), "playback radius outside profile");
    }
    check(!HoaNfcFilter::create(1, 7999, 1, 2) && !HoaNfcFilter::create(1, 384001, 1, 2),
          "sample rate outside profile");
    check(!HoaNfcFilter::create(8, 48000, 2, 1), "order outside filter bank");
    auto pressure = HoaNfcFilter::create(0, 48000, 0.1, 100).value();
    auto equal = HoaNfcFilter::create(31, 48000, 2, 2).value();
    for (const double x : {1.0, -0.6, 0.0, 1e-30})
        check(pressure.process(x) == x && equal.process(x) == x, "pressure and equal radii preserve PCM");
}

} // namespace

int main() {
    try {
        domain_and_identity();
        impulse_spectra();
        extremes();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
