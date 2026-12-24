// SPDX-License-Identifier: Apache-2.0
#include "ace_bits.hpp"

#include <algorithm>
#include <limits>

namespace ooa::dts::ace {
using namespace std::literals;

bool Bits::remaining_nonzero() const {
    auto rest = *this;
    while (rest.left())
        if (rest.read(std::min(32u, rest.left()))) return true;
    return false;
}

unsigned Bits::read(unsigned n) {
    std::uint64_t value;
    if (n > 32 || !reader.read(n, value)) throw "short_ace_payload"sv;
    return static_cast<unsigned>(value);
}

void Bits::skip(unsigned n) {
    if (!reader.skip(n)) throw "short_ace_payload"sv;
}

// TS 103 491 §8.2.10–14. The last unary symbol omits its terminator.
unsigned Bits::unary(unsigned alpha) {
    unsigned value = 0;
    while (value + 1 < alpha && !flag()) ++value;
    return value;
}

unsigned Bits::uniform(unsigned alpha) {
    if (alpha <= 1) return 0;
    const auto width = static_cast<unsigned>(std::bit_width(alpha - 1));
    const auto gap = (std::uint64_t{1} << width) - alpha;
    const auto prefix = read(width - 1);
    if (prefix < gap) return prefix;
    return static_cast<unsigned>((std::uint64_t{prefix} << 1) + read(1) - gap);
}

unsigned Bits::golomb(unsigned alpha, unsigned k) {
    if (alpha <= 1) return 0;
    if (k >= static_cast<unsigned>(std::bit_width(alpha - 1)) - 1) return uniform(alpha);
    const unsigned low = read(k);
    const auto value = low | (unary(1 + ((alpha - 1) >> k)) << k);
    if (value >= alpha) throw "invalid_ace_golomb_code"sv;
    return value;
}

unsigned Bits::limited(unsigned alpha, unsigned k, unsigned limit) {
    if (alpha <= 1) return 0;
    if (k >= 31) return uniform(alpha);
    limit = std::min(alpha - 1, std::max(limit, 1u << k));
    const auto value = golomb(limit + 1, k);
    return value == limit ? limit + uniform(alpha - limit) : value;
}

unsigned Bits::vlc(std::initializer_list<unsigned> widths, std::initializer_list<unsigned> escapes) {
    const auto start = [](const auto& table, std::size_t count) {
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < count; ++i) sum += std::uint64_t{1} << table.begin()[i];
        return sum;
    };
    const auto slot = unary(static_cast<unsigned>(widths.size()));
    auto value = start(widths, slot) + read(widths.begin()[slot]);
    const auto total = start(widths, widths.size());
    if (value + escapes.size() >= total) {
        const auto alt = static_cast<std::size_t>(value + escapes.size() - total);
        value = total + start(escapes, alt) + read(escapes.begin()[alt]);
    }
    if (value > std::numeric_limits<unsigned>::max()) throw "invalid_ace_size"sv;
    return static_cast<unsigned>(value);
}

unsigned Bits::limits(std::initializer_list<unsigned> widths) {
    unsigned total = 0;
    for (const auto width : widths) {
        const auto part = read(width);
        total += part;
        if (part != (1u << width) - 1) break;
    }
    return total;
}

int modular(int value, int low, int high) {
    const auto range = high - low + 1;
    const auto rem = (value - low) % range;
    return low + (rem < 0 ? rem + range : rem);
}

unsigned center_map(unsigned alpha, unsigned center, unsigned code) {
    if (center >= alpha || code >= alpha) throw "invalid_ace_center_code"sv;
    const auto last = alpha - 1;
    const bool reflect = center > last / 2;
    const auto pivot = reflect ? last - center : center;
    const auto mapped = code > 2 * pivot ? code :
        ((code & 1u) ? pivot + (code + 1) / 2 : pivot - code / 2);
    return reflect ? last - mapped : mapped;
}
} // namespace ooa::dts::ace
