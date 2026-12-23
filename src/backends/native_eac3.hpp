// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_aht.hpp"
#include "eac3_imdct.hpp"
#include "eac3_regions.hpp"
#include "eac3_samples.hpp"
#include "eac3_transient.hpp"

namespace ooa::eac3 {

// One coded source. Plane storage is valid until the next syncframe.
class NativePcm final : private BlockSink {
public:
    [[nodiscard]] ParseStatus read(std::span<const std::uint8_t> frame, const Header& header,
                                   Regions& regions, bool consistent_noise) noexcept;
    [[nodiscard]] bool apply_transients(const Header& header, const Regions& regions) noexcept;
    [[nodiscard]] float* plane(unsigned coded_channel) noexcept {
        return planes_[coded_channel].data();
    }
private:
    ParseStatus decode(Bits& mantissas, const AudioBlock& block) noexcept override;

    Noise noise_;
    AhtState aht_{};
    std::array<Imdct, 6> synthesis_;
    std::array<Transient, 5> transients_;
    std::array<std::array<float, 1536>, 6> planes_;
};

} // namespace ooa::eac3
