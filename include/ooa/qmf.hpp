// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <complex>
#include <memory>
#include <span>

namespace ooa {

// One instance per continuous PCM channel. Construction copies the §7.4
// prototype window and prepares the transform. Each call consumes one full hop.
class QmfAnalysis {
public:
    explicit QmfAnalysis(std::span<const float, 640> window);
    ~QmfAnalysis();
    QmfAnalysis(QmfAnalysis&&) noexcept;
    QmfAnalysis& operator=(QmfAnalysis&&) noexcept;

    void process(std::span<const double, 64> pcm,
                 std::array<std::complex<double>, 64>& bands) noexcept;
    void reset() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// One instance per continuous output signal. Bands are ordered low to high.
// With the §7.4 window, the analysis/synthesis impulse peak trails by 577
// samples. After the final input hop each stage drains in nine zero hops.
class QmfSynthesis {
public:
    explicit QmfSynthesis(std::span<const float, 640> window);
    ~QmfSynthesis();
    QmfSynthesis(QmfSynthesis&&) noexcept;
    QmfSynthesis& operator=(QmfSynthesis&&) noexcept;

    void process(const std::array<std::complex<double>, 64>& bands,
                 std::span<double, 64> pcm) noexcept;
    void reset() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa
