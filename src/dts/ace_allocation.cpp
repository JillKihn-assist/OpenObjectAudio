// SPDX-License-Identifier: Apache-2.0
#include "ace_stream.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>

namespace ooa::dts::ace {
namespace {
// TS 103 491 Tables 9-53..60. Both counts are predicted, but the first is
// the number of uncoded bands and the second counts MS-mono bands.
unsigned count(Bits& input, unsigned alphabet, bool predictive, unsigned reference) {
    if (!predictive) return input.uniform(alphabet);
    const int residual = negative_rice(input.limited(alphabet, 0, 7));
    return static_cast<unsigned>(modular(static_cast<int>(reference) + residual, 0,
                                         static_cast<int>(alphabet) - 1));
}

void stereo_modes(Bits& input, Stream& s, const Stream* previous) {
    // The full range includes the all-MS-mono case in Table 9-60.
    s.ms_mono = count(input, s.effective_bands + 1, s.predictive, previous ? previous->ms_mono : 0);
    const unsigned split = s.effective_bands - s.ms_mono;
    std::fill_n(s.stereo.begin() + split, s.ms_mono, 1u);
    if (s.active != 2 || split == 0) return;
    const bool shared = input.flag();
    const bool mid_side = shared && input.flag();
    std::array<bool, 3> lr{};
    for (unsigned b = 0; b < split; ++b) {
        const bool ms = shared ? mid_side : input.flag();
        s.stereo[b] = ms ? 3 : 2;
        if (!ms) lr[region(b)] = true;
    }
    if (!std::ranges::any_of(lr, [](bool value) { return value; }) || input.flag()) return;
    for (unsigned r = 0; r < lr.size(); ++r)
        if (lr[r] && input.flag()) s.lr_mode[r] = 1 + input.read(2);
}

int step(const Stream& s, unsigned band) {
    const unsigned bins = s.active * tables::bands(s.rate).size[band];
    return static_cast<int>(bins < 48 ? std::min(6u, bins) : bins / 8);
}

int ceil_steps(int amount, int quantum) {
    return (amount + quantum - 1) / quantum;
}

// Table 9-63 specifies the conversion and cap. The unmasked level
// estimator is an OOA choice made once for the entire stream.
Bands<int> estimated_adjustments(const Stream& s, int capacity) {
    const auto& config = tables::bands(s.rate);
    // Use the actual MDCT width at the Q4 precision of log_band_size.
    // Table 10-5 lists inconsistent logarithms for 16-bin bands.
    Bands<double> half_log_size{};
    for (unsigned b = 0; b < s.effective_bands; ++b)
        half_log_size[b] = std::round(16 * std::log2(config.size[b])) / 32;
    Bands<int> extra{};
    for (unsigned c = s.first; c < s.first + s.active; ++c) {
        const auto rms = [&](unsigned b) { return s.lognorm[c][b] - half_log_size[b]; };
        double envelope = std::max(0., rms(0));
        for (unsigned b = 0; b < s.effective_bands; ++b) {
            double reference;
            if (s.options.masking == Masking::envelope) {
                // Trace the rising flank from low to high frequencies.
                // One update per eight MDCT lines keeps the smoothing
                // distance constant across changes of band width.
                const auto level = std::max(0., rms(b));
                for (unsigned i = 0; i < config.size[b]; i += 8)
                    envelope = std::fma(.625, envelope, .375 * level);
                reference = envelope;
            } else {
                reference = b == 0 ? rms(1) : b + 1 == s.effective_bands ? rms(b - 1)
                                                                         : std::max(rms(b - 1), rms(b + 1));
            }
            const double excess = std::max(0., rms(b) - reference);
            const double boost = excess * s.channels * config.size[b];
            extra[b] = std::max(extra[b], static_cast<int>(std::min<double>(s.alloc_max[b], boost)));
        }
    }
    const int total = std::accumulate(extra.begin(), extra.end(), 0);
    const int cap = std::max(0, (capacity - 60) / 2);
    if (total > cap)
        for (auto& n : extra) n = static_cast<int>((std::int64_t{n} * cap) / total);
    return extra;
}

void read_adjustments(Bits& input, const Stream& s, Bands<int>& extra) {
    if (s.model == 2) {
        for (unsigned b = 0; b < s.effective_bands; ++b)
            if (extra[b] > step(s, b)) extra[b] -= step(s, b);
    }
    const auto length = s.model ? input.uniform(s.effective_bands + 1)
                                : input.flag() ? 0 : input.uniform(s.effective_bands) + 1;
    for (unsigned b = 0; b < length; ++b) {
        const int quantum = step(s, b);
        // The final step reaches the maximum, and has no unary terminator.
        const unsigned limit = static_cast<unsigned>(ceil_steps(s.alloc_max[b], quantum));
        extra[b] += static_cast<int>(input.unary(limit + 1)) * quantum;
    }
}

// Tables 9-61..62. Search the Q10 intercept. Keep the suffix at the
// guaranteed budget and raise interior gaps to the smallest VQ budget.
Bands<int> curve(const Stream& s, int budget, const Bands<int>& extra, StreamTrace* trace) {
    const auto& config = tables::bands(s.rate);
    const int slope = 82 + 8 * static_cast<int>(s.parameter);
    const int guaranteed = static_cast<int>(s.active);
    if (s.options.refinement == Refinement::per_bin_tail)
        budget -= guaranteed * static_cast<int>(s.effective_bands - s.coded_bands);
    Bands<int> result{};
    const auto cost = [&](int intercept) {
        int bits = 0;
        bool has_vq = false;
        for (unsigned b = s.coded_bands; b-- > 0;) {
            const int per_line = std::max(0, intercept - static_cast<int>(b) * slope - (b > 19 ? 1024 : 0));
            const int base = (per_line * static_cast<int>(config.size[b] * s.channels)) >> 10;
            const int quota = std::min(s.alloc_max[b], base + (intercept ? extra[b] : 0));
            has_vq |= quota >= s.alloc_min[b];
            result[b] = has_vq ? std::max(quota, s.alloc_min[b]) : guaranteed;
            bits += result[b];
        }
        return bits;
    };
    int lo = 0, hi = 8 << 10;
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if (cost(mid) <= budget) lo = mid;
        else hi = mid;
    }
    cost(lo);
    if (trace) trace->intercept = lo;
    return result;
}

// Tables 9-65..68. The zero-delta code is shifted by the number of
// negative steps, including the final step clipped at zero.
void differential(Bits& input, Stream& s, const Bands<int>& reference, unsigned nref, int floor) {
    struct Range { int base, limit, step; unsigned pivot, alphabet; };
    Bands<Range> ranges{};
    unsigned largest = 0;
    for (unsigned b = 0; b < s.coded_bands; ++b) {
        const int limit = s.alloc_max[b] - static_cast<int>(s.active);
        const int base = b < nref ? std::clamp(reference[b] - floor, 0, limit) : 0;
        const int quantum = step(s, b);
        const auto pivot = static_cast<unsigned>(ceil_steps(base, quantum));
        const auto alphabet = pivot + 1 + static_cast<unsigned>(ceil_steps(limit - base, quantum));
        largest = std::max(largest, alphabet);
        ranges[b] = {base, limit, quantum, pivot, alphabet};
    }
    const auto k = input.unary(static_cast<unsigned>(std::bit_width(largest - 1)));
    for (unsigned b = 0; b < s.coded_bands; ++b) {
        const auto [base, limit, quantum, pivot, alpha] = ranges[b];
        const auto value = center_map(alpha, pivot, input.golomb(alpha, k));
        const int steps = static_cast<int>(value) - static_cast<int>(pivot);
        s.alloc[b] = static_cast<int>(s.active) + std::clamp(base + quantum * steps, 0, limit);
    }
}

void foundation(Bits& input, Stream& s, bool basic, StreamTrace* trace) {
    Bands<int> base{};
    if (basic) base = curve(s, static_cast<int>(input.left()) - (s.active == 1 ? 60 : 72), {}, trace);
    const auto shift = input.unary(7);
    const auto largest = *std::max_element(s.alloc_max.begin(), s.alloc_max.begin() + s.coded_bands);
    const auto k = input.uniform(static_cast<unsigned>(largest >> shift) + 1);
    for (unsigned b = 0; b < s.coded_bands; ++b) {
        const int limit = s.alloc_max[b] >> shift;
        const auto code = input.golomb(static_cast<unsigned>(limit + 1), k);
        const int value = basic ? modular((base[b] >> shift) + negative_rice(code), 0, limit)
                                : static_cast<int>(code);
        s.alloc[b] = value << shift;
    }
}
} // namespace

void read_allocation(Bits& input, Stream& s, const Stream* previous, StreamTrace* trace) {
    const auto inactive = count(input, s.effective_bands + 1, s.predictive,
                                previous ? s.effective_bands - previous->coded_bands : 0);
    s.coded_bands = s.effective_bands - inactive;
    if (!s.coded_bands) {
        if (input.left() >= s.effective_bands * s.active)
            std::fill_n(s.alloc.begin(), s.effective_bands, static_cast<int>(s.active));
        return;
    }
    if (s.channels == 2) stereo_modes(input, s, previous);
    s.model = input.uniform(6);
    const bool basic = s.model == 5 && input.flag();
    if (s.model < 4 || basic) {
        // Table 9-56 specifies 11 symbols. The optional experimental
        // prediction uses the full slope range of Table 9-62 and a
        // truncated unary delta. Both share the same sync syntax.
        if (!s.predictive) s.parameter = input.unary(11);
        else if (s.options.prediction == Prediction::unary21)
            s.parameter = center_map(21, previous->parameter, input.unary(21));
        else s.parameter = center_map(11, previous->parameter, input.uniform(11));
    }

    if (s.model == 4) {
        if (s.predictive) {
            // The previous vector was split into spectral and refinement
            // budgets. Differential prediction uses the unsplit quotas.
            auto base = previous->alloc;
            const int channels = static_cast<int>(previous->active);
            for (unsigned b = 0; b < previous->coded_bands; ++b)
                base[b] += channels * previous->refinement[b];
            differential(input, s, base, previous->coded_bands, channels);
        } else {
            differential(input, s, {}, 0, 0);
        }
    } else if (s.model == 5) {
        foundation(input, s, basic, trace);
    } else {
        Bands<int> extra{};
        if (s.model != 1) extra = estimated_adjustments(s, static_cast<int>(input.left() + input.used()));
        if (trace) trace->estimated = extra;
        if (s.model == 3) {
            int estimate = static_cast<int>(s.coded_bands);
            for (unsigned b = 0; b < s.coded_bands; ++b) {
                const int quantum = step(s, b);
                estimate += (extra[b] + quantum / 2) / quantum;
            }
            const auto base = curve(s, static_cast<int>(input.left()) - estimate, extra, trace);
            differential(input, s, base, s.coded_bands, static_cast<int>(s.active));
        } else {
            read_adjustments(input, s, extra);
            s.alloc = curve(s, static_cast<int>(input.left()), extra, trace);
        }
    }
    // Tables 9-62 and 9-68 assign only coded bands. This experiment
    // extends the minimum to every effective band as described in Table 9-38.
    // Table 9-70 spends the uncoded suffix entirely on refinement.
    if (s.options.refinement == Refinement::per_bin_tail)
        std::fill(s.alloc.begin() + s.coded_bands, s.alloc.begin() + s.effective_bands, static_cast<int>(s.active));
}
} // namespace ooa::dts::ace
