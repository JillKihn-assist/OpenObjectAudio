// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ooa::eac3 {

using Bins = std::array<std::uint8_t, 256>;

// Raw bitstream codes, with the Annex E defaults for bamode == 0.
struct AllocationParameters {
    unsigned fscod{}; // Validated base rate index (48, 44.1 or 32 kHz).
    unsigned sdcycod{2}, fdcycod{1}, sgaincod{1}, dbpbcod{2}, floorcod{7};
    unsigned cplfleak{}, cplsleak{};
    unsigned sr_shift{}; // Legacy sample rate divisor is 2^sr_shift.
    bool zero_snr{}; // All SNR offset codes in the block are zero.
};

// Raw 5-, 4- and 3-bit codes from the active delta allocation.
struct DeltaSegment {
    unsigned offset{}, length{}, code{};
};

// [begin, end) uses absolute transform bins. snr_offset = (coarse - 15) * 64 + fine * 4.
[[nodiscard]] bool allocate_bits(const AllocationParameters& params, const Bins& exponents,
                                 unsigned begin, unsigned end, int snr_offset, unsigned fgaincod,
                                 bool aht, std::span<const DeltaSegment> delta, Bins& bap) noexcept;

} // namespace ooa::eac3
