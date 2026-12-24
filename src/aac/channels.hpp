// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "windows.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace ooa::aac {
class Filterbank;

// One IAMF substream with a validated AAC-LC rate index and one or two channels.
class Decoder {
public:
    // Each substream owns its overlap and PNS history. The element decodes
    // its substreams in order using one set of FFT plans and scratch space.
    Decoder(Filterbank& bank, unsigned rate_index, unsigned channels, unsigned substream = 0);

    // One raw_data_block, 1024 samples per plane. A rejected block leaves
    // PCM, the previous windows and the noise generator unchanged.
    [[nodiscard]] bool decode(std::span<const std::uint8_t> au, std::span<float> planar) noexcept;

private:
    Filterbank& bank_;
    unsigned rate_index_;
    std::vector<Spectrum> overlap_;
    std::array<bool, 2> kbd_{};
    std::uint32_t seed_;
};

} // namespace ooa::aac
