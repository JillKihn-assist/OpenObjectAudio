// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_hd.hpp>
#include <ooa/iec61937.hpp>

namespace ooa {

struct DtsAccessUnitResult;
namespace iec { class DtsIvReader; }

// Offline DTS type IV, single burst on eight lanes. One ExSS 0, optionally
// preceded by a normal BE16 Core and zero padding to a 32-bit boundary.
// Framing and ExSS navigation are checked, audio stays encoded.
[[nodiscard]] Iec61937Result pack_iec61937_dts_hd(std::span<const std::uint8_t> access_unit);

// In a stream, ExSS headers that omit static fields inherit the last
// accepted directory and mixing layout. Standalone ExSS needs initial timing.
class DtsHdBurstPacker {
  public:
    enum class Carrier { eight_channel, two_channel };
    explicit DtsHdBurstPacker(Carrier carrier = Carrier::eight_channel) : carrier_(carrier) {}
    [[nodiscard]] Iec61937Result push(std::span<const std::uint8_t> access_unit);
    void reset() noexcept { *this = DtsHdBurstPacker(carrier_); }

  private:
    friend class iec::DtsIvReader;
    // Let the receiver use the directory with inherited fields already resolved.
    Iec61937Result push_inspected(std::span<const std::uint8_t>, DtsAccessUnitResult&);

    Carrier carrier_;
    DtsHdDeclaration declaration_{};
    unsigned lbr_clock_{}, lbr_ticks_{};
    unsigned lbr_assets_{}; // Logical IDs whose decoder duration matched the previous ExSS.
    bool declared_core_{};
};

} // namespace ooa
