// SPDX-License-Identifier: Apache-2.0
// The named sets of binaural impulse responses that liboar's binaural renderer
// holds. third_party/oar/binaural-filters.json lists their files, formats,
// digests and channel mapping.
#pragma once

#include "ooa/cpp_export.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace ooa {

struct BinauralFilterSet {
    std::string_view name;
    std::string_view description;
    std::string_view source;      // The pinned project and revision.
    // SHA-256 over the set's WAVE files: orders 1 to 4, left then right ear.
    std::string_view sha256;
    std::uint32_t sample_rate{};  // Of the responses, in Hz.
    std::uint32_t length{};       // Samples per response.
    // Responses per ear and Ambisonic order up to this one, one for each
    // AmbiX component (ACN order, SN3D).
    std::uint32_t ambisonic_order{};
    std::uint32_t iamf_profile{}; // IAMF's binaural_filter_profile code.
};

// In the order of their IAMF codes.
[[nodiscard]] OOA_CPP_PUBLIC std::span<const BinauralFilterSet> binaural_filter_sets() noexcept;
// Null when no set has the name.
[[nodiscard]] OOA_CPP_PUBLIC const BinauralFilterSet* find_binaural_filter_set(std::string_view name) noexcept;
inline constexpr std::string_view default_binaural_filter_set = "oar-ambient"; // liboar's default.

} // namespace ooa
