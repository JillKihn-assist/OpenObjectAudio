// SPDX-License-Identifier: Apache-2.0
#include "oamd_mix.hpp"

#include <ear/dsp/gain_interpolator.hpp>

namespace ooa::oamd_render {
void mix(const float* const* inputs, float* const* outputs, long begin, long end,
         unsigned length, unsigned phase, const Matrix& start, const Matrix& target) noexcept {
    using DSP = ear::dsp::LinearInterpMatrix;
    // Use local offsets for libear. Even negative preroll and large media
    // timestamps have the same small exact integral interpolation phase.
    const long ramp_end = std::min(end, begin + static_cast<long>(length - phase));
    if (begin < ramp_end) {
        // At the final sample write the exact endpoint with the constant
        // kernel. Floating multiplication by the reciprocal can round below 1.
        const long interior = ramp_end - (ramp_end - begin == length - phase);
        if (begin < interior)
            DSP::apply_interp(inputs, outputs, begin, interior, static_cast<long>(phase) + 1 - begin, 0,
                              length, start, target);
        begin = interior;
    }
    if (begin < end) DSP::apply_constant(inputs, outputs, begin, end, target);
}
} // namespace ooa::oamd_render
