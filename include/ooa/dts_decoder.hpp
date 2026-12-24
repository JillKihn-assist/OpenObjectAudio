// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_hd.hpp>
#include <ooa/speaker_layout.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace ooa {

// The decoded channel profile. XLL carrier signatures distinguish MA X
// and MA X IMAX. Inspect standard_heights and objects for extension output.
enum class DtsPcmProfile {
    unknown, core, es, core_96_24, hd_hra, hd_ma, hd_ma_x, hd_ma_x_imax, express,
    exss_mix = 11 // Values 9 and 10 are DTS-UHD in the host ABI.
};

// compatibility_bed selects the encoded bed before the DTS:X height unfold.
// hd_mode1_v1 selects the two-layer HD point-object profile explicitly.
// hd_objects_v1 also supports the 5.1 object carrier and position-derived folds.
// hd_expanded_sources enables multi-component D0 and five-source D4.
enum class DtsPresentation { automatic, compatibility_bed, hd_mode1_v1, hd_objects_v1, hd_expanded_sources };

struct DtsPoint {
    struct Update {
        unsigned offset{}; // Decoded samples from the start of this output.
        double azimuth_degrees{}, elevation_degrees{};
    };
    unsigned index{};
    double azimuth_degrees{}, elevation_degrees{}; // Right-positive azimuth, unit radius.
    std::vector<float> pcm{};
    std::vector<Update> updates{}; // Subsequent physical AU positions.
};

enum class DtsDecodeFailure { none, framing, unsupported, corrupt, heights, unsupported_heights,
                              backend, allocation };

struct DtsPcmResult {
    std::string_view error{};
    DtsPcmProfile profile{};
    // True for compatible Core or ES playback during XLL acquisition or
    // stream changes. Sample-exact seeks also require filter history.
    bool compatibility_fallback{};
    bool standard_heights{}; // Four decoded overhead planes in the 7.1.4 bed.
    unsigned sample_rate{}, frames{}, channels{};
    std::vector<SpeakerRole> speakers{}; // Output order, sides before rears.
    std::vector<float> pcm{}; // Interleaved in speaker order, unity full scale, no clipping.
    DtsHdFold hd_fold{};
    unsigned hd_declarations{}, hd_position_mask{};
    bool hd_static_fields{}, hd_core_residual{};
    std::vector<DtsPoint> objects{}; // Separate mono planes, one position per AU.
    DtsDecodeFailure failure{};
    std::size_t error_offset{}; // Relative to this AU.
    unsigned core_padding_samples{}; // Included in frames, per channel at the output sample rate.
    // Standalone XLL has no Core fallback during acquisition or a switch.
    bool xll_muted{};   // Scheduled silence while waiting for the lossless frame.
    bool xll_fade_in{}; // First due frame after a change of XLL stream ID.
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
    // Decode preceding AUs in order to prime filters and XLL buffering.
    // Discard their PCM. A standalone XLL wait can return an empty result
    // with no error during preroll.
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
