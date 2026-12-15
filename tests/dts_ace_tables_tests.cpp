// SPDX-License-Identifier: Apache-2.0
#include <ooa_dts_ace.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <stdexcept>

namespace {
namespace tables = ooa::dts::ace::tables;

void vector_limits() {
    // Count unsigned N-dimensional pyramid vectors of weight K as weak
    // compositions. Advance until a 32-bit index or the 256-pulse cap binds.
    for (unsigned n = 1; n <= std::size(tables::max_k); ++n) {
        std::uint64_t count = 1;
        unsigned k = 0;
        while (k < 256) {
            const auto next = count * (n + k) / (k + 1);
            if (next > UINT32_MAX) break;
            ++k;
            count = next;
        }
        if (tables::max_k[n - 1] != k) throw std::runtime_error("ACE pyramid pulse limit");
        if (n == 1) continue;

        // A sign is needed per nonzero coordinate. For uniform magnitudes
        // the probability of a nonzero coordinate is K/(N+K-1).
        const auto signs = (n * k + n + k - 2) / (n + k - 1);
        if (tables::max_bits[n - 2] != std::bit_width(count - 1) + signs)
            throw std::runtime_error("ACE pyramid index and sign allocation");
    }
}

void transform_partitions() {
    for (unsigned rate : {44100u, 48000u}) {
        const auto& config = tables::bands(rate);
        unsigned start{};
        for (unsigned i = 0; i < std::size(config.size); ++i) {
            const auto width = config.size[i];
            if (config.boundary[i] != start || width % 8 != 0 || width < 8 ||
                width > std::size(tables::max_k))
                throw std::runtime_error("ACE time-frequency partition");
            start += width;
        }
        if (start != 1024 || config.boundary[22] != start)
            throw std::runtime_error("ACE incomplete transform");
        const auto largest = std::max_element(std::begin(config.size), std::end(config.size));
        if (*largest != (rate == 44100 ? 208u : 176u))
            throw std::runtime_error("ACE sample-rate selection");
    }
}

void interpolation() {
    // On a constant decimated signal each polyphase output should be
    // close to 1/64 before the interpolation gain. The full FIR has unit DC.
    double dc = 0;
    for (unsigned phase = 0; phase < 64; ++phase) {
        double response = 0;
        for (unsigned i = phase; i < 1024; i += 64)
            response += tables::lfe[std::min(i, 1023u - i)];
        if (std::abs(64 * response - 1) > 0.00051)
            throw std::runtime_error("ACE LFE phase response");
        dc += response;
    }
    if (std::abs(dc - 1) > 1e-12) throw std::runtime_error("ACE LFE DC response");
}
} // namespace

int main() {
    vector_limits();
    transform_partitions();
    interpolation();
}
