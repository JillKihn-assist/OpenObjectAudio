// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ajoc_decorr.hpp"
#include "ajoc_matrix.hpp"
#include <ooa/qmf.hpp>

#include <optional>

namespace ooa::ac4 {

// One static SIMPLE 5.0/5.1 downmix, index 13. A new segment starts with a
// fresh bank. Each output belongs to the preceding matrix and metadata AU.
class AjocQmf {
public:
    explicit AjocQmf(unsigned fullband_upmix, bool lfe = false);

    [[nodiscard]] std::vector<float> push(std::span<const float> interleaved, AjocFrame frame);
    // The last IMDCT right half is windowed against a zero spectrum.
    [[nodiscard]] std::vector<float> finish(std::span<const float> tail);

private:
    struct WetSignal {
        unsigned index{}; // Signalled d, including gaps in the enable mask.
        AjocDecorr filter;
        std::array<std::complex<double>, 64> bands;
    };
    std::vector<QmfAnalysis> analysis_;
    std::vector<QmfSynthesis> synthesis_;
    std::vector<WetSignal> wet_;
    std::optional<AjocFrame> pending_;
    AjocMatrix current_, target_;
    unsigned remaining_{};
    std::vector<float> samples_;
    std::vector<double> carry_;

    void advance(const AjocFrame& frame, unsigned slot);
    std::vector<float> emit(std::span<const float> samples, const AjocFrame& next);
};

} // namespace ooa::ac4
