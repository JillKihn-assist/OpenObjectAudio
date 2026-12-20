// SPDX-License-Identifier: Apache-2.0
#include "dts_uhd_burst.hpp"
#include "iec61937_internal.hpp"

#include <algorithm>

namespace ooa::iec {

std::string_view UhdSequence::pack(const dts::UhdUnit& unit, std::span<const std::uint8_t> au,
                                   std::vector<Iec61937Burst>& bursts) const {
    // Pc counts two-word IEC 60958 frames. All bursts together span one AU.
    const auto frames = 4 * unit.ticks / count;
    const auto period = frames * (channels / 2);
    if (frames * count != 4 * unit.ticks || !std::has_single_bit(period) || period < 512 || period > 16384)
        return "unsupported DTS-UHD burst period";
    const auto pc = static_cast<std::uint16_t>(0x0811 | ((std::countr_zero(period) - 9) << 8));

    // Split the physical AU evenly, giving the early bursts one extra byte.
    // Both mappings count MBControl and the optional chunk header in Pd.
    const std::size_t header = fefe ? 12 : 1;
    const auto part = au.size() / count;
    const auto extra = au.size() % count;
    const auto largest = part + (extra != 0);
    if (!part || largest > period * 4 - detail::iec61937_overhead - header)
        return "DTS-UHD access unit outside multi-burst capacity";
    std::vector<std::uint8_t> payload(header + largest);
    if (fefe) {
        payload[1] = 1; // Keep the second index, reserved bytes, Aux1, Aux2 and status at zero.
        payload[8] = payload[9] = 0xfe;
    }
    bursts.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
        const auto n = part + (i < extra);
        payload.resize(header + n);
        payload[0] = control(i);
        if (fefe) {
            payload[10] = static_cast<std::uint8_t>(n >> 8);
            payload[11] = static_cast<std::uint8_t>(n);
        }
        std::ranges::copy(au.first(n), payload.data() + header);
        bursts.push_back(detail::pack_iec61937_be(payload, unit.clock * 4, static_cast<std::uint16_t>(channels),
                                                  static_cast<std::uint16_t>(frames), pc,
                                                  static_cast<std::uint16_t>(payload.size())));
        au = au.subspan(n);
    }
    return {};
}

} // namespace ooa::iec
