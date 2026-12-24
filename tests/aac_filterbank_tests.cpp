// SPDX-License-Identifier: Apache-2.0
#include "../src/aac/filterbank.hpp"

#include <array>
#include <cmath>
#include <iterator>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>

namespace {
using ooa::aac::Sequence;
using ooa::aac::Spectrum;
using std::numbers::pi;

// Independent KBD reference. Integrate I0 by midpoint quadrature, then
// normalize by the sum over both endpoints of the Kaiser window.
template<unsigned n>
auto kbd(unsigned alpha) {
    std::array<double, n + 1> sum{};
    for (unsigned i = 0; i <= n; ++i) {
        const double x = 2. * i / n - 1;
        const double z = pi * alpha * std::sqrt(1 - x * x);
        if (i) sum[i] = sum[i - 1];
        for (unsigned j = 0; j < 32; ++j) sum[i] += std::exp(z * std::cos(pi * (j + .5) / 32));
    }
    const double total = sum.back();
    for (auto& v : sum) v = std::sqrt(v / total);
    return sum;
}

double rise(unsigned i, unsigned length, bool use_kbd) {
    if (!use_kbd) return std::sin(pi * (i + .5) / (2 * length));
    static const auto long_window = kbd<1024>(4);
    static const auto short_window = kbd<128>(6);
    return length == 1024 ? long_window[i] : short_window[i];
}

// Add sparse cosine sums to a single continuous timeline. The short
// transforms start at sample 448 and share 128 samples with each neighbour.
void reference(std::span<double> pcm, const Spectrum& bins, Sequence sequence, bool previous, bool current) {
    const unsigned n = sequence == Sequence::eight_short ? 128 : 1024;
    for (unsigned index = 0; index < bins.size(); ++index) {
        if (bins[index] == 0) continue;
        const unsigned k = index % n;
        const unsigned start = n == 128 ? 448 + index - k : 0;
        for (unsigned t = 0; t < 2 * n; ++t) {
            const bool left = t < n;
            const unsigned i = left ? t : 2 * n - 1 - t;
            const bool shape = left && index < n ? previous : current;
            double weight = rise(i, n, shape);
            if ((left && sequence == Sequence::long_stop) || (!left && sequence == Sequence::long_start))
                weight = i < 448 ? 0 : i >= 576 ? 1 : rise(i - 448, 128, shape);
            const double angle = pi / n * (t + .5 + n / 2) * (k + .5);
            pcm[start + t] += bins[index] * std::cos(angle) * weight / (32768 * n);
        }
    }
}
} // namespace

int main() {
    struct Frame {
        Sequence sequence;
        bool kbd;
    };
    constexpr Frame frames[]{
        {Sequence::only_long, true}, {Sequence::long_start, false}, {Sequence::eight_short, true},
        {Sequence::eight_short, false}, {Sequence::long_stop, true}, {Sequence::long_start, true},
        {Sequence::eight_short, true}, {Sequence::long_stop, false}, {Sequence::only_long, false},
    };
    ooa::aac::Filterbank filterbank;
    Spectrum overlap{};
    std::array<float, 1024> pcm;
    std::array<double, (std::size(frames) + 1) * 1024> timeline{};
    bool previous = false;
    unsigned at = 0;
    for (const auto [sequence, current] : frames) {
        Spectrum bins{};
        for (unsigned w = 0; w < 8; ++w) {
            bins[w * 128] = 32768. * (w + 1);
            bins[w * 128 + 127] = -32768. * (9 - w);
        }
        reference(std::span(timeline).subspan(at), bins, sequence, previous, current);
        filterbank.synthesize(bins, sequence, previous, current, overlap, pcm);
        for (const float sample : pcm) {
            if (!(std::abs(sample - timeline[at]) < 1e-8))
                throw std::runtime_error("AAC-LC synthesis differs at sample " + std::to_string(at));
            ++at;
        }
        previous = current;
    }
}
