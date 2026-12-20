// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/synthesis.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using ooa::ac4::Synthesis;
using std::numbers::pi;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// Independent KBD reference via I0(x) = mean(exp(x cos(theta))) over [0, pi].
// Include both kernel endpoints, then mirror the rising window into the tail.
std::vector<double> window(unsigned n) {
    std::vector<double> w(2 * n);
    double sum = 0;
    for (unsigned i = 0; i <= n; ++i) {
        const double r = 2. * i / n - 1.;
        const double alpha = n < 768 ? 4.5 : n < 1536 ? 4. : 3.;
        const double x = alpha * pi * std::sqrt(1 - r * r);
        for (unsigned j = 0; j < 32; ++j)
            sum += std::exp(x * std::cos(pi * (j + .5) / 32));
        w[i] = sum;
    }
    for (unsigned i = 0; i < n; ++i) w[2 * n - 1 - i] = w[i] = std::sqrt(w[i] / sum);
    return w;
}

double basis(unsigned n, unsigned t, unsigned k) {
    return std::cos(pi / n * (t + .5 + n / 2) * (k + .5));
}

void compare(unsigned n, unsigned t, float actual, double expected) {
    if (std::abs(actual - expected) <= 1e-9 + 6e-8 * std::abs(expected)) return;
    throw std::runtime_error("N=" + std::to_string(n) + " sample=" + std::to_string(t) +
                             " got " + std::to_string(actual) + " expected " + std::to_string(expected));
}

void tones(unsigned n, std::span<const double> w) {
    Synthesis synthesis(n);
    std::vector<double> spectrum(n), tail(n);
    std::vector<float> pcm(n);
    const std::array bins{0u, 85u, n / 2, n - 1};
    for (int sign : {1, -1, 0, 0}) {
        spectrum[85] = sign * 256.;
        spectrum[0] = sign < 0 ? 41. : 0.;
        spectrum[n / 2] = sign < 0 ? -93. : 0.;
        spectrum[n - 1] = sign < 0 ? 73. : 0.;
        const auto direct = [&](unsigned t) {
            double sum = 0;
            for (const unsigned k : bins) sum += spectrum[k] * basis(n, t, k);
            return sum * w[t] / n;
        };
        CHECK(synthesis.process(spectrum, pcm));
        for (unsigned t = 0; t < n; ++t) {
            compare(n, t, pcm[t], direct(t) + tail[t]);
            tail[t] = direct(n + t);
        }
        if (sign == 1) {
            const auto saved = pcm;
            CHECK(!synthesis.process(std::span(spectrum).first(n / 2), pcm));
            CHECK(!synthesis.process(spectrum, std::span(pcm).first(n - 1)));
            CHECK(pcm == saved);
        }
    }
    spectrum[85] = 256;
    CHECK(synthesis.process(spectrum, pcm));
    synthesis.reset();
    spectrum[85] = 0;
    CHECK(synthesis.process(spectrum, pcm));
    CHECK(std::ranges::all_of(pcm, [](float v) { return v == 0; }));
}

// Forward MDCT of a signal confined to the intersection of two windows.
// All bins participate. Aliases must cancel at both edges and in the middle.
void impulses(unsigned n, std::span<const double> w) {
    Synthesis synthesis(n);
    std::vector<double> source(n), spectrum(n);
    std::vector<float> pcm(n);
    const std::array positions{0u, n / 2 - 1, n / 2, n - 1};
    source[0] = .75;
    source[n / 2 - 1] = -.5;
    source[n / 2] = 1.25;
    source[n - 1] = -.25;
    for (const unsigned offset : {n, 0u}) {
        for (unsigned k = 0; k < n; ++k) {
            spectrum[k] = 0;
            for (const auto t : positions)
                spectrum[k] += 2 * source[t] * w[offset + t] * basis(n, offset + t, k);
        }
        CHECK(synthesis.process(spectrum, pcm));
        for (unsigned t = 0; t < n; ++t) compare(n, t, pcm[t], offset ? 0. : source[t]);
    }
}
} // namespace

int main() try {
    for (const unsigned n : {384u, 512u, 768u, 960u, 1024u, 1536u, 1920u, 2048u}) {
        const auto w = window(n);
        tones(n, w);
        impulses(n, w);
    }
    try {
        Synthesis short_block(480);
        throw std::runtime_error("Unexpected partial block support");
    } catch (const std::invalid_argument&) {}
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
