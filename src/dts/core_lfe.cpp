// SPDX-License-Identifier: Apache-2.0
#include "core_lfe.hpp"

#include <ooa_dts_tables.hpp>

#include <algorithm>

namespace ooa::dts {

void CoreLfe::synthesize(std::span<const std::int32_t> input, unsigned lfe_mode,
                         std::span<std::int32_t> pcm) {
    // TS 102 114 C.3.7 and D.8. Each phase takes every 64th or 128th
    // coefficient of the 512-tap FIR, starting with the newest sample.
    const auto factor = lfe_mode == 1 ? 128u : 64u;
    const auto& filter = lfe_mode == 1 ? tables::lfe128 : tables::lfe64;
    const auto taps = filter.size() / factor;
    auto out = pcm.begin();
    for (const auto sample : input) {
        std::copy_backward(history_.begin(), history_.begin() + taps - 1, history_.begin() + taps);
        history_[0] = sample;
        for (unsigned phase = 0; phase < factor; ++phase) {
            double value = 0;
            for (unsigned i = 0; i < taps; ++i)
                value += history_[i] * filter[i * factor + phase];
            *out++ = static_cast<std::int32_t>(std::clamp(value, -8388608.0, 8388607.0));
        }
    }
}

} // namespace ooa::dts
