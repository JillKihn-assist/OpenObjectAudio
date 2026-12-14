// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_probe.hpp>
#include <ooa/speaker_layout.hpp>

#include <array>
#include <memory>
#include <optional>
#include <vector>

namespace ooa {

// Nominal presentation indices. A declared copy can have fewer speakers.
enum class TruehdPresentation { two_channel, six_channel, eight_channel, fourth, automatic };

struct TruehdPcmResult {
    static constexpr unsigned max_channels = 16;
    TruehdStatus status{};
    std::size_t consumed_bytes{};
    std::uint64_t byte_offset{};
    std::string_view error{};
    std::uint64_t output_sample{};
    unsigned frames{}, channels{};
    unsigned presentation{}, substream_mask{};
    // Static storage, valid after reset and destruction. OOA places sides before rears.
    std::span<const SpeakerRole> speakers{};
    // Presentation 3 has signals in declared slot order instead of a speaker layout.
    std::vector<OamdSlot> fourth_slots{};
    // New metadata on this AU only. An absent offset has no inferred timestamp.
    std::optional<TruehdOamd> oamd{};
    // Signed 24-bit interleaved PCM at 48000 Hz. Read frames * channels on unit_ready.
    std::array<std::int32_t, 40 * max_channels> pcm{};
    // Non-padding EXTRA_DATA without an Evolution declaration in the current major sync.
    bool uninterpreted_extra{};
};

// Serial worker for aligned 48 kHz FBA. Begin at a major sync.
// Four-substream carriers require an explicit presentation.
// Resubmit the unconsumed suffix after each AU. A failure is sticky until reset.
class TruehdDecoder {
  public:
    TruehdDecoder();
    explicit TruehdDecoder(TruehdPresentation presentation);
    // Independent checkpoint including partial AU bytes and predictors.
    TruehdDecoder(const TruehdDecoder&);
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
