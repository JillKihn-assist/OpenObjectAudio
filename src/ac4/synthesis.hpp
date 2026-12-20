// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <memory>
#include <span>

namespace ooa::ac4 {

// TS 103 190-1 §5.5, one continuous channel at a fixed base-rate long
// block size (1536, 1920 or 2048). Each call emits N pIMDCT samples
// before frame alignment, QMF processing or sample-rate conversion.
class Synthesis {
public:
    explicit Synthesis(std::size_t frame_length);
    ~Synthesis();
    Synthesis(Synthesis&&) noexcept;
    Synthesis& operator=(Synthesis&&) noexcept;

    // A size mismatch leaves both the destination and the overlap intact.
    [[nodiscard]] bool process(std::span<const double> spectrum, std::span<float> pcm) noexcept;
    void reset() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa::ac4
