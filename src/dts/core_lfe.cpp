// SPDX-License-Identifier: Apache-2.0
#include "core_lfe.hpp"

#include <ooa_dts_tables.hpp>
#ifdef OOA_HAVE_DTS_VQ
#include <ooa_dts_vq.hpp>
#endif

#include <algorithm>

namespace ooa::dts {

void CoreLfe::push(std::int32_t sample) {
    std::copy_backward(history_.begin(), history_.end() - 1, history_.end());
    history_[0] = sample;
}

void CoreLfe::advance(std::span<const std::int32_t> input) {
    for (const auto sample : input) push(sample);
}

void CoreLfe::synthesize(std::span<const std::int32_t> input, unsigned lfe_mode,
                         std::span<std::int32_t> pcm) {
    // TS 102 114 C.3.7 and D.8. Each phase takes every 64th or 128th
    // coefficient of the 512-tap FIR, starting with the newest sample.
    const auto factor = lfe_mode == 1 ? 128u : 64u;
    const auto& filter = lfe_mode == 1 ? tables::lfe128 : tables::lfe64;
    const auto taps = filter.size() / factor;
    auto out = pcm.begin();
    for (const auto sample : input) {
        push(sample);
        for (unsigned phase = 0; phase < factor; ++phase) {
            double value = 0;
            for (unsigned i = 0; i < taps; ++i)
                value += history_[i] * filter[i * factor + phase];
            *out++ = static_cast<std::int32_t>(std::clamp(value, -8388608.0, 8388607.0));
        }
    }
}

#ifdef OOA_HAVE_DTS_VQ
void CoreLfe::reference(std::span<const std::int32_t> input, std::span<std::int32_t> pcm) {
    auto out = pcm.begin();
    for (const auto sample : input) {
        push(sample);
        for (unsigned phase = 0; phase < 64; ++phase) {
            std::int64_t value{};
            for (unsigned i = 0; i < history_.size(); ++i)
                value += std::int64_t{history_[i]} * tables::lfeFixed[i * 64 + phase];
            const auto rounded = (value + (1 << 22)) >> 23;
            *out++ = static_cast<std::int32_t>(std::clamp<std::int64_t>(rounded, -8388608, 8388607));
        }
    }
}

void CoreLfe::reference96(std::span<const std::int32_t> input, std::span<std::int32_t> pcm) {
    // TS 102 114 §6.2.4.7 places the 2x stage after 64x reconstruction.
    // Stage the 48 kHz samples in the upper half for forward expansion in place.
    const auto base = pcm.last(input.size() * 64);
    reference(input, base);
    auto out = pcm.begin();
    for (const auto current : base) {
        // XLL residual probes give complementary Q23 weights 2097471 and
        // 6291137. Round the two phases independently across frame boundaries.
        const auto step = std::int64_t{current - previous_} * 2097471;
        *out++ = previous_ + static_cast<std::int32_t>((step + (1 << 22)) >> 23);
        *out++ = current + static_cast<std::int32_t>((-step + (1 << 22)) >> 23);
        previous_ = current;
    }
}
#endif

} // namespace ooa::dts
