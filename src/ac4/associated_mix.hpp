// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "asf_decoder.hpp"

#include <deque>
#include <optional>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

// A version-1 presentation with a main and an associated audio channel
// group: presentation_config 2, or 5 with one main-type and one
// associated-type content classifier (Part 2 tables 53 and 54). Each group
// has one local audio substream at a common sample rate. Both groups are
// decoded on every frame, so a mode change keeps both histories. The output
// uses the main group's channel layout and order (pres_ch_mode,
// §6.3.3.1.27) and mixes after the group gains of §4.8.4, the main scaling
// and user gain of §4.8.3.17 and the mono panning of §5.10.2.3.
class AssociatedMix {
public:
    enum class Mode : unsigned char { main, associated, combined };

    // Part 2 table 56, in the channel order shared by mixing and export.
    enum class Label : unsigned char { L, R, C, Ls, Rs, LFE, Lb, Rb, Lw, Rw, Tfl, Tfr };
    [[nodiscard]] static std::vector<Label> labels(unsigned channel_mode);

    struct Result {
        std::string_view error{};
        std::vector<float> pcm{}; // Interleaved in the main layout. Empty during priming.
        // Presentation dialnorm, DRC flag, sg_gain and associated mixing data
        // of the input AU. Dialogue and EMDF cover both groups.
        InputMetadata input{};
        unsigned main_group{}, associated_group{}; // Positions in the presentation.
    };

    // Each frame keeps the mode and user gain current when it is decoded.
    // Its PCM may leave later, after the codec lookahead.
    void set_mode(Mode mode) noexcept { mode_ = mode; }
    // g_assoc in [-inf, 0] dB. Larger values and NaN select 0 dB.
    void set_associated_gain_db(double db) noexcept;

    [[nodiscard]] Result decode(const AsfDecoder::Input& input, bool multichannel = true, bool seven_channel = true);
    // Each call drains one resampler tail of both groups.
    [[nodiscard]] std::vector<float> finish();

    [[nodiscard]] unsigned channels() const noexcept { return main_.channels(); }
    [[nodiscard]] unsigned channel_mode() const noexcept { return main_.channel_mode(); }
    [[nodiscard]] unsigned associated_channels() const noexcept { return associated_.channels(); }
    [[nodiscard]] unsigned sample_rate() const noexcept { return main_.sample_rate(); }
    [[nodiscard]] unsigned frame_rate_index() const noexcept { return main_.frame_rate_index(); }
    [[nodiscard]] unsigned transmission_index() const noexcept { return main_.transmission_index(); }
    [[nodiscard]] std::optional<unsigned> associated_classifier() const noexcept { return classifier_; }

    // Clockwise speaker angles of the horizontal-plane subset (table 33)
    // for a main channel mode, in output order. LFE and heights are absent.
    struct Speaker {
        unsigned channel;
        double degrees;
    };
    [[nodiscard]] static std::vector<Speaker> horizontal(unsigned channel_mode);
    // §5.10.2.3 gains of a mono signal at pan_associated degrees, one per
    // output channel of the main mode.
    [[nodiscard]] static std::vector<double> pan(unsigned channel_mode, double degrees);

private:
    struct Gains {
        std::vector<double> main;       // One per output channel.
        std::vector<double> associated; // Output channel by associated channel.
    };
    Gains gains(const InputMetadata& input, unsigned main_position, unsigned associated_position) const;
    std::vector<float> mix(const Gains& gains, const std::vector<float>& main,
                           const std::vector<float>& associated) const;

    AsfDecoder main_, associated_;
    std::deque<Gains> pending_; // Decoded frames whose PCM has not left yet.
    // Associated channel k feeds output channel map_[k]. Empty for mono.
    std::vector<unsigned> map_;
    unsigned main_mode_{};
    std::optional<unsigned> classifier_;
    Mode mode_{Mode::combined};
    double associated_gain_{1.0};
};

} // namespace ooa::ac4
