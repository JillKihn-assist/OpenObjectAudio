// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ooa::dts {

class CoreLfe {
public:
    // Preserve the lossy history when XLL supplies an independent LFE plane.
    void advance(std::span<const std::int32_t> input);
    // Dequantized Q23 samples. LFF 1 produces 128 samples per input, LFF 2 produces 64.
    void synthesize(std::span<const std::int32_t> input, unsigned lfe_mode,
                    std::span<std::int32_t> pcm);
#ifdef OOA_HAVE_DTS_VQ
    // The fixed 64x response is the reference for XLL difference signals.
    void reference(std::span<const std::int32_t> input, std::span<std::int32_t> pcm);
    // Double-rate XLL uses the same 64x reference followed by 2x interpolation.
    void reference96(std::span<const std::int32_t> input, std::span<std::int32_t> pcm);
#endif

private:
    void push(std::int32_t sample);
    std::array<std::int32_t, 8> history_{};
#ifdef OOA_HAVE_DTS_VQ
    std::int32_t previous_{};
#endif
};

} // namespace ooa::dts
