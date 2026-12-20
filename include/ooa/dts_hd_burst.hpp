// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/iec61937.hpp>

namespace ooa {

// Offline DTS type IV, single burst on eight lanes. One ExSS 0, optionally
// preceded by a normal BE16 Core and zero padding to a 32-bit boundary.
// Framing and ExSS navigation are checked, audio stays encoded.
[[nodiscard]] Iec61937Result pack_iec61937_dts_hd(std::span<const std::uint8_t> access_unit);

// In a stream, ExSS headers that omit static fields inherit the last
// declared clock and duration. A standalone ExSS needs an initial declaration.
class DtsHdBurstPacker {
  public:
    enum class Carrier { eight_channel, two_channel };
    explicit DtsHdBurstPacker(Carrier carrier = Carrier::eight_channel) : carrier_(carrier) {}
    [[nodiscard]] Iec61937Result push(std::span<const std::uint8_t> access_unit);
    void reset() noexcept { declared_clock_ = declared_ticks_ = lbr_assets_ = 0; }

  private:
    Carrier carrier_;
    unsigned declared_clock_{}, declared_ticks_{};
    unsigned lbr_assets_{}; // Logical IDs whose decoder duration matched the previous ExSS.
    bool declared_core_{};
};

} // namespace ooa
