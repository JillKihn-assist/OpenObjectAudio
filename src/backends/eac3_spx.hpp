// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_regions.hpp"
#include "eac3_samples.hpp"

namespace ooa::eac3 {

// The block carries validated bands and resolved coordinates. Apply after
// coupling and rematrixing, before the inverse transform.
void apply_spx(const AudioBlock& block, Noise& noise, Spectrum& spectrum) noexcept;

} // namespace ooa::eac3
