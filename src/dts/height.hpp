// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_hd.hpp>

namespace ooa::dts {

inline bool height_prefix(const DtsXllFrame& frame) {
    return frame.aligned_tail_word == 0x02000850;
}

struct HeightResult {
    bool present{}; // Complete fixed-layout 7.1.4 extension.
    std::string_view error{}; // Empty when the extension is absent or valid.
    std::array<std::array<std::int32_t, 512>, 4> pcm{}; // Signed 24-bit TFL, TFR, TBL, TBR.
};

// Use the asset and ExSS bytes from the same parse_dts_hd result.
[[nodiscard]] HeightResult decode_height(const DtsHdAsset& asset,
                                        std::span<const std::uint8_t> exss) noexcept;

} // namespace ooa::dts
