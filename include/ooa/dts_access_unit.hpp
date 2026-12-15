// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_hd.hpp>
#include <ooa/dts_probe.hpp>
#include <optional>

namespace ooa {

struct DtsAccessUnitResult {
    DtsProbeStatus status{};
    std::size_t consumed_bytes{}, required_bytes{};
    std::size_t byte_offset{}; // Start of the failing substream or alignment.
    std::string_view error{};
    DtsFrame core{}; // Separate substream or a single synchronized ExSS asset. Borrows the input.
    DtsHdFrame hd{};
    std::size_t exss_offset{};
    // Physical descriptor selected for this AU. The directory keeps its
    // original order and all component offsets remain relative to ExSS.
    std::optional<unsigned> asset_slot{};
    [[nodiscard]] DtsHdAsset& asset() noexcept { return hd.assets[asset_slot.value_or(0)]; }
    [[nodiscard]] const DtsHdAsset& asset() const noexcept { return hd.assets[asset_slot.value_or(0)]; }
    [[nodiscard]] bool has_core() const noexcept { return core.frame_bytes != 0; }
    [[nodiscard]] bool has_hd() const noexcept { return hd.byte_count != 0; }
};

// Read one Core, one ExSS 0, or a BE16 Core and a zero-aligned ExSS 0.
// A raw stream may need lookahead to determine the end of an AU. Retain
// and extend the entire prefix on need_more. Set at_end at EOF or for an
// isolated packet. For an exact packet require consumed_bytes == bytes.size().
[[nodiscard]] DtsAccessUnitResult inspect_dts_access_unit(
    std::span<const std::uint8_t> bytes, bool at_end = false) noexcept;

} // namespace ooa
