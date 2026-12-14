// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_probe.hpp>

#include <array>
#include <memory>

namespace ooa {

struct TruehdPcmResult {
    TruehdStatus status{};
    std::size_t consumed_bytes{};
    std::uint64_t byte_offset{};
    std::string_view error{};
    std::uint64_t output_sample{};
    unsigned frames{}, channels{};
    // Signed 24-bit interleaved PCM. Read frames * channels on unit_ready.
    // Mono C, stereo L R, or 5.1 L R C LFE Ls Rs. Sample rate is 48000 Hz.
    std::array<std::int32_t, 40 * 6> pcm{};
};

// Serial worker for the 0x31EA compatibility profile. Begin at a major sync.
// Resubmit the unconsumed suffix after each AU. A failure is sticky until reset.
class TruehdDecoder {
  public:
    TruehdDecoder();
    ~TruehdDecoder();
    [[nodiscard]] TruehdPcmResult push(std::span<const std::uint8_t> bytes);
    [[nodiscard]] TruehdPcmResult finish() noexcept;
    void reset() noexcept;

  private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa
