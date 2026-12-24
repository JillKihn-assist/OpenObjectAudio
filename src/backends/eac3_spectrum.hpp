// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_bits.hpp"
#include "eac3_regions.hpp"
#include "eac3_samples.hpp"

namespace ooa::eac3 {

struct AhtState;

// The parser supplies validated bin ranges and allocation pointers. Coefficients
// include the coded exponents and the factor of two used by the inverse transform
// (16-bit mantissa 0x4000 at exponent zero gives 1.0). SPX and programme gains follow.
[[nodiscard]] ParseStatus decode_spectrum(Bits& bits, const AudioBlock& block, AhtState& aht,
                                          Noise& noise, Spectrum& spectrum) noexcept;

} // namespace ooa::eac3
