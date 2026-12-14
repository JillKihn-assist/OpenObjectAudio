// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_probe.hpp>
#include <ooa/speaker_layout.hpp>

#include <array>
#include <memory>

namespace ooa {

// Nominal presentation indices. A declared copy can have fewer speakers.
enum class TruehdPresentation { two_channel, six_channel, eight_channel, automatic };

struct TruehdPcmResult {
    static constexpr unsigned max_channels = 8;
    TruehdStatus status{};
    std::size_t consumed_bytes{};
    std::uint64_t byte_offset{};
    std::string_view error{};
    std::uint64_t output_sample{};
    unsigned frames{}, channels{};
    unsigned presentation{}, substream_mask{};
    // Static storage, valid after reset and destruction. OOA places sides before rears.
    std::span<const SpeakerRole> speakers{};
    // Signed 24-bit interleaved PCM at 48000 Hz. Read frames * channels on unit_ready.
    std::array<std::int32_t, 40 * max_channels> pcm{};
};

// Serial worker for the 0x31EA/0x31EB compatibility profile. Begin at a major sync.
// Four-substream carriers require an explicit compatibility presentation.
// Resubmit the unconsumed suffix after each AU. A failure is sticky until reset.
class TruehdDecoder {
  public:
    TruehdDecoder();
    explicit TruehdDecoder(TruehdPresentation presentation);
    ~TruehdDecoder();
    [[nodiscard]] TruehdPcmResult push(std::span<const std::uint8_t> bytes);
    [[nodiscard]] TruehdPcmResult finish() noexcept;
    void reset() noexcept;

  private:
    struct State;
    std::unique_ptr<State> state_;
    TruehdPresentation presentation_;
};

} // namespace ooa
