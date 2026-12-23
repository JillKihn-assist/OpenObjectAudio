// SPDX-License-Identifier: Apache-2.0
#include "ace_stream.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace ooa::dts::ace {
namespace {

// TS 103 491, Tables 9-95 and 8-24. Carry the exponent in Q4 and
// round the level up to even after the fixed-point base-two exponential.
unsigned levels(unsigned budget, unsigned n, double log_size) {
    if (budget < 3) return 1;
    const unsigned half_log = static_cast<unsigned>(log_size * 16) / 2;
    const auto exponent = std::min(16 * (budget - 2), 16 * budget / (n - 1) + half_log - 16);
    if (exponent < 8) return 1;
    if (exponent >= 128) return 256;
    const auto scale = exp2_q9((exponent & 15) << 3);
    return ((scale >> (9 - (exponent >> 4))) + 1u) & ~1u;
}

// Size of the unsigned pyramid. Table 10-17 limits K so the final
// binomial fits in 32 bits. Its intermediate product needs up to 41.
unsigned alphabet(unsigned n, unsigned k) {
    const auto last = n + k - 1;
    const auto steps = std::min(k, n - 1);
    std::uint64_t size = 1;
    for (unsigned i = 1; i <= steps; ++i) size = size * (last - steps + i) / i;
    return static_cast<unsigned>(size);
}

struct Codebook {
    unsigned pulses, size;
};

// The component model uses the normal-resolution codebook's own
// bit limits (Table 9-107) for the split decision in Table 9-93.
constexpr unsigned low_bits[]{10, 17, 23, 29, 35};

unsigned split_limit(const Stream& stream, unsigned n) {
    if (!stream.highres && n <= 6 && stream.options.partition != Partition::joint)
        return low_bits[n - 2];
    return tables::max_bits[n - 2];
}

// Table 9-107 estimates K in Q9. The longest index together with
// min(K, N) signs gives the hard bound on the bit cost.
Codebook codebook(unsigned n, unsigned budget, unsigned remaining, bool highres) {
    if (budget < 2) return {0, 1};
    auto limit = tables::max_k[n - 1];
    if (!highres) limit = std::min(limit, 128u);
    const auto cap = !highres && n <= 6 ? low_bits[n - 2]
                   : n <= 5 ? tables::max_bits[n - 2] : 32u + std::min(n, limit);
    const auto exponent = (std::min(cap, budget) << 9) / (n - 1);
    const auto& coeff = tables::k_estimation[n - 2];
    const auto scaled = (exp2_q9((exponent & 511) >> 2) * coeff[1] << (exponent >> 9)) >> 9;
    const auto estimate = (int(scaled) - int(coeff[0]) + 255) >> 9;
    auto k = static_cast<unsigned>(std::clamp(estimate, 1, int(limit)));
    auto size = alphabet(n, k);
    while (static_cast<unsigned>(std::bit_width(size - 1)) + std::min(k, n) > remaining) {
        size = static_cast<unsigned>(std::uint64_t{size} * k / (n + k - 1));
        --k;
    }
    return {k, size};
}

// Unrank in descending first-coordinate order. The prefix of size
// P(n,k-1) contains precisely the vectors with a nonzero first entry.
// Removing one pulse or one zero advances through Pascal's triangle.
void unpack(Bits& bits, Codebook code, std::span<float> out) {
    auto [k, size] = code;
    auto index = bits.uniform(size);
    auto n = static_cast<unsigned>(out.size());
    for (auto& sample : out) {
        unsigned magnitude = 0;
        while (k) {
            const auto prefix = static_cast<unsigned>(std::uint64_t{size} * k / (n + k - 1));
            if (index >= prefix) {
                size -= prefix;
                index -= prefix;
                break;
            }
            size = prefix;
            ++magnitude;
            --k;
        }
        const auto value = static_cast<float>(magnitude);
        sample = magnitude && bits.flag() ? -value : value;
        --n;
    }
}

// Tables 9-98..102. Interpret the missing operator before the level
// scale as multiplication. The third sine coefficient is called both
// c and d in Table 9-99.
void recondition(std::span<float> values, unsigned pulses, unsigned blocks, unsigned level) {
    if (!level || 2 * pulses >= blocks) return;
    const auto length = values.size() / blocks;
    if (length < 4) return;
    constexpr double scale[]{0., .36, .47, .75};
    const auto density = double(pulses) / double(values.size());
    const auto angle = std::numbers::pi / 4 * std::exp(3 * std::pow(density, .73) * scale[level]);
    const auto a = std::cos(angle), b = std::sin(angle), c = std::sin(2 * angle);
    const auto inv = 1. / std::sqrt(a * a + 2 * b * b + c * c);
    const auto rotate = [&](std::span<float> slot) {
        for (std::size_t i = 0; i + 4 <= length; i += 4) {
            const auto x = slot[i], y = slot[i + 1], z = slot[i + 2], w = slot[i + 3];
            slot[i]     = static_cast<float>((a*x - b*y + b*z - c*w) * inv);
            slot[i + 1] = static_cast<float>((b*x + a*y + c*z + b*w) * inv);
            slot[i + 2] = static_cast<float>((-b*x - c*y + a*z + b*w) * inv);
            slot[i + 3] = static_cast<float>((c*x - b*y - b*z + a*w) * inv);
        }
    };
    std::array<float, 208> lanes;
    for (unsigned block = 0; block < blocks; ++block) {
        auto slot = values.subspan(block * length, length);
        if (length % 4) {
            rotate(slot);
            std::ranges::reverse(slot);
        }
        rotate(slot);
        const auto columns = length / 4;
        for (std::size_t i = 0; i < 4 * columns; ++i) lanes[(i % 4) * columns + i / 4] = slot[i];
        std::copy_n(lanes.begin(), 4 * columns, slot.begin());
    }
}

// Return whether pulses or spectral hole filling supplied a shape.
bool decode(Bits& bits, Stream& stream, unsigned budget, unsigned remaining, unsigned blocks,
            float gain, std::span<float> out, unsigned depth, double log_size) {
    const auto n = static_cast<unsigned>(out.size());
    budget = std::min(budget, remaining);
    if (n >= 4 && depth <= 3u + stream.highres && budget > split_limit(stream, n)) {
        const auto start = bits.used();
        // Experimental slot order: centre-map only nodes that cover one
        // time slot (Table 9-92 num_blocks), in either window.
        const auto mode = stream.highres ? stream.direct_partition()
                        : stream.options.partition == Partition::slot
                            ? (blocks == 1 ? Partition::centered : Partition::component)
                        : stream.short_frame ? stream.direct_partition() : stream.options.partition;
        auto [first, second, left, right, final] = partition(bits, budget, n, log_size, mode);
        remaining -= bits.used() - start;
        auto a = out.first((n + 1) / 2);
        auto b = out.subspan(a.size());
        if (first < second) {
            std::swap(first, second);
            std::swap(left, right);
            std::swap(a, b);
        }
        const unsigned parts = (blocks + 1) / 2;
        const auto before = bits.used();
        const bool has_a = decode(bits, stream, first, remaining, parts, gain * left, a,
                                  depth + 1, log_size - 1);
        const auto spent = bits.used() - before;
        if (!final && first > spent + 3) second += first - spent - 3;
        const bool has_b = decode(bits, stream, second, remaining - spent, parts, gain * right, b,
                                  depth + 1, log_size - 1);
        // An interior split can leave one child too few bits for a
        // pulse. Restore this node's gain locally so its parent's
        // signalled energy ratio survives. Endpoints already do this.
        if (!final && has_a != has_b) normalize(has_a ? a : b, gain);
        return has_a || has_b;
    }
    const auto code = codebook(n, budget, remaining, stream.highres);
    if (code.pulses) {
        unpack(bits, code, out);
        recondition(out, code.pulses, blocks, stream.conditioning);
    } else if (stream.shf) {
        for (auto& sample : out) sample = stream.random() < .5f ? -1.f : 1.f;
    } else {
        std::ranges::fill(out, 0.f);
        return false;
    }
    normalize(out, gain);
    return true;
}
} // namespace

void normalize(std::span<float> values, float gain) {
    double energy = 0;
    for (float value : values) energy += double(value) * value;
    if (energy == 0) return;
    const auto factor = gain / std::sqrt(energy);
    for (auto& value : values) value = static_cast<float>(value * factor);
}

Split partition(Bits& bits, unsigned budget, unsigned n, double log_size, Partition mode) {
    if (!budget) return {0, 0, 1, 0, true};
    const auto q = levels(budget, n, log_size);
    const auto start = bits.used();
    const auto rank = bits.uniform(q + 1);
    // Experimental long-window order. Table 8-22 puts equal norms
    // first. Table 9-94 itself describes direct indices.
    const auto index = mode == Partition::centered ? center_map(q + 1, q / 2, rank) : rank;
    const auto available = budget - (bits.used() - start);
    if (!index) return {0, available, 0, 1, true};
    if (index == q) return {available, 0, 1, 0, true};

    // Table 10-19 stores signed Q11 log-ratios through the midpoint.
    // The second half exchanges the two branches, including gain and sign.
    const auto entry = tables::beta[q / 2 - 1][std::min(index, q - index)];
    const auto beta = index > q / 2 ? -entry : entry;
    // Table 9-89 supplies the two component lengths and their joint log size.
    // For the component model only the budget difference uses the shared
    // degrees of freedom of the two normalized vectors. Keep Q at full size.
    const auto dimension = mode == Partition::joint ? n : n / 2;
    const auto delta = (-(int(dimension) - 1) * beta + 1023) >> 11;
    const auto first = static_cast<unsigned>(std::clamp((int(available) - delta + 1) / 2, 0, int(available)));
    const auto ratio = std::exp2(beta / 1024.);
    const auto right = 1. / std::sqrt(1. + ratio);
    return {first, available - first, static_cast<float>(right * std::sqrt(ratio)),
            static_cast<float>(right), false};
}

void read_vector(Bits& bits, Stream& stream, unsigned band, unsigned budget, unsigned remaining,
                 unsigned blocks, float gain, std::span<float> out) {
    decode(bits, stream, budget, remaining, blocks, gain, out, 0, tables::bands(stream.rate).log_size[band]);
}
} // namespace ooa::dts::ace
