// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace ooa {

// The backend profile for this decoded channel presentation. Inspect
// standard_heights separately. No object signals or positions are returned.
enum class DtsPcmProfile {
    unknown, core, es, core_96_24, hd_hra, hd_ma, hd_ma_x, hd_ma_x_imax, express
};

// compatibility_bed selects the encoded bed before the DTS:X height unfold.
enum class DtsPresentation { automatic, compatibility_bed };

enum class DtsDecodeFailure { none, framing, unsupported, corrupt, heights, unsupported_heights,
                              backend, allocation };

struct DtsPcmResult {
    std::string_view error{};
    DtsPcmProfile profile{};
    // True for a lower reported profile or known initial multi-set XLL
    // recovery. A false flag is not a bit-exactness guarantee.
    bool compatibility_fallback{};
    bool standard_heights{}; // Verified DTS:X fixed 7.1.4 channel presentation.
    unsigned sample_rate{}, frames{}, channels{};
    std::vector<SpeakerRole> speakers{}; // Output order, sides before rears.
    std::vector<float> pcm{}; // Interleaved in speaker order, unity full scale, no clipping.
    DtsDecodeFailure failure{};
    std::size_t error_offset{}; // Relative to this AU.
    explicit operator bool() const noexcept { return profile != DtsPcmProfile::unknown; }
};

// Serial worker. One complete AU per call: a Core frame, a single ExSS 0
// frame, or big-endian 16-bit Core followed by ExSS 0 on a 4-byte boundary.
// Retain the decoder across AUs for filter history. Reset after failure or
// discontinuity. Returned PCM and identities are owned by the result.
class DtsDecoder {
  public:
    explicit DtsDecoder(DtsPresentation presentation = DtsPresentation::automatic);
    ~DtsDecoder();
    // Decode complete preceding AUs in order. Discard this output: the
    // cold multi-set XLL recovery AU can contain only the compatible bed.
    [[nodiscard]] DtsPcmResult preroll(std::span<const std::uint8_t> access_unit);
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    void reset() noexcept;

  private:
    DtsPcmResult consume(std::span<const std::uint8_t> access_unit, bool preroll);
    struct State;
    DtsPresentation presentation_;
    std::unique_ptr<State> state_;
};

} // namespace ooa
