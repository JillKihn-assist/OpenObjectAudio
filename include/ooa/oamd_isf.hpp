// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd.hpp>
#include <span>

namespace ooa {

// Full-range outputs of the TS 103 190-2 Annex A.2.1 matrices.
enum class IsfOutputSpeaker {
    left, right, centre, left_surround, right_surround, left_back, right_back,
    top_front_left, top_front_right, top_back_left, top_back_right,
    top_left, top_right, left_screen, right_screen
};

// Each row identifies one component of a single complete M.U.L.Z format.
// coefficients[input * outputs.size() + output] is a signed amplitude gain.
// LFE bypasses the matrix. Inputs and outputs may be permuted with their coefficients.
struct OamdIsfMatrixView {
    std::span<const OamdIsfSlot> inputs;
    std::span<const IsfOutputSpeaker> outputs;
    std::span<const float> coefficients;
};

} // namespace ooa
