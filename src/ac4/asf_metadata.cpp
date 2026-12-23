// SPDX-License-Identifier: Apache-2.0
#include "asf_metadata.hpp"
#include "asf_bits.hpp"
#include "fields.hpp"

#include <bit>
#include <limits>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

bool channel_lfe(const Ac4Audio& audio) {
    return audio.channel_count == 6 || audio.channel_count == 8;
}

enum class Syntax { part1, grouped_v0, grouped_v1, presentation };

struct Metadata : AsfBits {
    Syntax syntax;

    void optional(unsigned width) {
        if (read()) (void)read(width);
    }

    unsigned variable(unsigned width) {
        unsigned value;
        if (!variable_bits(bits, width, 0, value)) throw "invalid AC-4 metadata extension"sv;
        return value;
    }

    void skip(std::uint64_t length) {
        if (length > bits.remaining_bits()) throw "AC-4 metadata exceeds substream"sv;
        (void)bits.skip(static_cast<std::size_t>(length));
    }

    // Part 1 table 16 and Part 2 §§6.2.2.2–3 end in byte_align.
    // A complete trailing byte belongs outside the declared substream.
    void end_of_substream() const {
        if (bits.remaining_bits() >= 8) throw "unexpected bytes after AC-4 metadata"sv;
    }

    void loudness() {
        if (syntax == Syntax::grouped_v1) {
            (void)read(); // b_loudcorr_dialgate
        } else {
            if (read(2) == 3) (void)read(4);
            if (read(4)) {
                optional(3);
                (void)read();
            }
        }
        optional(11); // Relative gate.
        optional(14); // Speech gate and type.
        for (unsigned i = 0; i < 4; ++i) optional(11); // Short-term and true peaks.
        if (syntax != Syntax::grouped_v1 && read()) {
            while (!read()) {} // Programme boundary distance.
            (void)read();
            optional(11);
        }
        optional(13); // Loudness range and practice.
        optional(11);
        optional(11);
        if (syntax == Syntax::presentation || syntax == Syntax::grouped_v1) optional(8);
        if (read()) {
            std::uint64_t length = read(5);
            if (length == 31) length += variable(4);
            auto extension = region(length);
            // Part 2 §6.2.7.3 embeds the real-time compensation flag
            // and value inside the Part 1 table 68 extension for sus_ver 0.
            if (syntax == Syntax::grouped_v0) extension.optional(8);
        }
    }

    // Part 1 table 67 carries corrections beside the coefficients.
    // Part 2 §6.2.9 signals them separately in loud_corr.
    void stereo_mix(bool lfe, bool inline_correction) {
        if (!read()) return;
        skip(6); // LoRo centre and surround gains.
        if (inline_correction) optional(5);
        optional(6); // LtRt centre and surround gains.
        if (inline_correction) optional(5);
        if (lfe) optional(5);
        skip(2); // Preferred downmix method.
    }

    void surround_history(unsigned mode) {
        if (mode <= 4) {
            optional(3); // Previous downmix.
            optional(4); // Previous upmix.
        } else if (read()) { // No extra bits for 5/2/0.
            if (mode <= 6) skip(2);
            else if (mode >= 9) skip(1);
        }
        skip(4); // Phase and attenuation flags.
    }

    // Part 1 tables 67–69 and Part 2 §6.2.7. Version 0 carries its
    // own dialnorm and downmix coefficients even inside a group.
    void basic_metadata(InputMetadata& input, const Ac4Audio& audio) {
        const bool extended = syntax == Syntax::grouped_v1;
        if (!extended) input.dialnorm_dbfs = -0.25 * read(7);
        if (!read()) return;
        if (read()) {
            if (extended) {
                skip(8); // Substream loudness.
                if (read()) loudness();
            } else {
                loudness();
            }
        }
        const auto channels = audio.channel_count;
        if (channels == 2) optional(5); // Previous downmix.
        if (channels >= 5) {
            if (!extended) stereo_mix(channel_lfe(audio), true);
            surround_history(*audio.channel_mode);
        }
        optional(1); // DC blocking.
    }

    void extended_metadata(const Ac4Audio& audio, std::optional<unsigned> classifier) {
        const auto channels = audio.channel_count;
        // Part 2 §6.2.7.4 refers sus_ver 0 to Part 1 §4.3.12.4.
        // For one substream only the classifier implies a mixing role.
        if (syntax != Syntax::grouped_v1 && (classifier == 2 || classifier == 3 || classifier == 5)) {
            for (unsigned i = 0; i < 3; ++i) optional(8);
            if (channels == 1) (void)read(8); // pan_associated
        }
        if (syntax == Syntax::grouped_v1 ? read() != 0 : classifier == 4) {
            optional(2);
            optional(channels == 1 ? 8 : 18);
        }
        if (read() && audio.channel_mode) {
            // Part 2 §6.3.8.4. Only active front channels carry a dialogue flag.
            if (channels != 2) optional(1); // C
            if (channels >= 2) {
                optional(1); // L
                optional(1); // R
            }
            if (channels >= 5) skip(2); // Ls, Rs
            if (channels >= 7) skip(2); // Lb/Rb, Lw/Rw or Tfl/Tfr
            if (channel_lfe(audio)) skip(1);
        }
        optional(4); // Event probability.
    }

    // A declared inner length cannot borrow bits from the next field.
    Metadata region(std::uint64_t size) {
        auto inner = *this;
        skip(size);
        (void)inner.bits.limit(static_cast<std::size_t>(size));
        return inner;
    }

    Metadata sized_region(unsigned width) {
        std::uint64_t size = read(width);
        if (read()) size += std::uint64_t{variable(3)} << width;
        return region(size);
    }

    void compression_curve() {
        skip(8); // Lower and upper null levels.
        if (read(4)) {
            skip(5);
            optional(9); // Additional boost section.
        }
        if (read(5)) {
            skip(6);
            optional(10); // Additional cut section.
        }
        if (!read()) {
            skip(32);
            optional(10); // Adaptive attack and release thresholds.
        }
    }

    // Tables 71–73, 163, 168–169 and §5.7.9.3.2. The extra pair of a
    // 7_X element shares an existing DRC group with L/R or Ls/Rs.
    void modes(unsigned groups, unsigned length, ToolConfig::Drc& config) {
        const unsigned subframe = length == 384 ? 384 : (length == 960 || length == 1920 ? 320 : 256);
        const unsigned subframes = length / subframe;
        std::array<std::optional<unsigned>, 8> by_id{};
        config.modes = read(3) + 1;
        for (unsigned m = 0; m < config.modes; ++m) {
            const unsigned id = read(3);
            if (id > 3) skip(10);
            unsigned gains = 0;
            if (read()) {
                const auto previous = by_id[read(3)];
                if (!previous) throw "unknown AC-4 DRC repeat profile"sv;
                gains = *previous;
            } else if (!read()) { // Custom profile.
                if (read()) compression_curve();
                else {
                    const auto shape = read(2);
                    if (shape && !groups) throw "unsupported AC-4 object DRC channel groups"sv;
                    gains = shape ? (groups * subframes) << (shape - 1) : 1;
                }
            }
            by_id[id] = gains;
            config.gain_counts[m] = gains;
        }
        skip(3); // drc_eac3_profile
    }

    void drc_data(const ToolConfig::Drc& config) {
        if (!config.modes) throw "missing AC-4 DRC configuration"sv;
        bool curve = false;
        for (unsigned m = 0; m < config.modes; ++m) {
            const auto count = config.gain_counts[m];
            if (!count) {
                curve = true;
                continue;
            }
            // Table 74 includes the two version bits in the gain set.
            std::uint64_t size = read(6);
            if (read()) size += std::uint64_t{variable(2)} << 6;
            auto set = region(size);
            const auto version = set.read(2);
            if (version <= 1) {
                set.skip(7);
                for (unsigned i = 1; i < count; ++i) (void)set.symbol(16); // A.62
            }
            if (!version && set.bits.remaining_bits()) throw "AC-4 DRC gain size mismatch"sv;
            // Versions above zero may contain additional opaque bits.
        }
        if (curve) skip(3); // Reset flag and reserved bits.
    }

    // Part 2 §6.3.3.1.21 uses Part 1 table 168 for these layouts.
    // Object signals allow curves and a single gain without channel groups.
    void drc_frame(InputMetadata& input, bool independent, const Ac4Audio& audio,
                   unsigned frame_length, ToolConfig::Drc& config) {
        if (independent) config.modes = 0;
        input.drc = read();
        if (!input.drc) return;
        if (independent) {
            const unsigned groups = !audio.channel_mode ? 0 : audio.channel_count >= 5 ? 3 : 1;
            modes(groups, frame_length, config);
        }
        drc_data(config);
    }

    // Tables 76–78 and 171. Bound the parameter words without applying
    // the enhancement or carrying its signal-processing state.
    void dialogue(unsigned channels, bool independent, ToolConfig& config) {
        if (independent || read()) {
            const auto method = read(2);
            skip(2); // de_max_gain
            const auto mask = read(3);
            if (!channels && mask) throw "unsupported AC-4 object dialogue channel mask"sv;
            const auto available = channels == 1 ? 1u : channels == 2 ? 6u : 7u; // L, R, C
            if (mask & ~available) throw "invalid AC-4 dialogue channel mask"sv;
            config.dialogue = ToolConfig::Dialogue{method, static_cast<unsigned>(std::popcount(mask))};
        }
        if (!config.dialogue) throw "missing AC-4 dialogue configuration"sv;
        const auto [method, count] = *config.dialogue;
        if (!count) return;
        const auto cross = method & 1;
        if (cross && count > 1 && (independent || !read())) skip(5 * (count - 1));
        if (!independent && read()) return; // Reuse the preceding parameters.
        const bool mid_side = !cross && count == 2 && read();
        const auto absolute = 12 + 2 * cross; // A.58 or A.60
        const auto parameters = (count - mid_side) * 8;
        if (independent) (void)symbol(absolute);
        for (unsigned i = independent ? 1 : 0; i < parameters; ++i)
            (void)symbol(absolute + 1);
        if (method >= 2) skip(5);
    }

    // Tables 18 and 79. Count complete inline payloads, including unknown
    // types. The terminator is part of the current audio substream.
    unsigned emdf() {
        unsigned count = 0;
        while (const auto id = read(5)) {
            if (id == 31) (void)variable(5);
            const auto offset = read();
            if (offset) (void)variable(11);
            if (read()) (void)variable(11);
            if (read()) (void)variable(2);
            optional(8);
            if (!read()) {
                const bool aligned = !offset && read();
                if (aligned) skip(2);
                if (offset || aligned) skip(7);
            }
            skip(std::uint64_t{variable(8)} * 8);
            ++count;
        }
        return count;
    }

    // Part 2 §§6.2.2.3, 6.2.9 and 6.3.3.1.27–31. The caller supplies the
    // audio whose mode equals pres_ch_mode. Only a static A-JOC
    // downmix has a separate core (5.X) among the supported layouts.
    void presentation(InputMetadata& input, bool independent, const Ac4Audio& audio,
                      unsigned frame_length, ToolConfig& config, unsigned groups) {
        const int mode = audio.channel_mode ? static_cast<int>(*audio.channel_mode) : -1;
        if (read()) {
            std::uint64_t bytes = read(4) + 1;
            if (bytes == 16) bytes += variable(2);
            (void)bits.align_to_byte();
            auto extra = region(bytes * 8);
            extra.skip(1); // Immersive indicator.
            if (mode == -1) extra.skip(1); // Common OAMD timing.
            if (extra.read()) {
                extra.optional(16);
                extra.skip(11); // Advanced DE threshold and gain.
            }
        }
        input.dialnorm_dbfs = -0.25 * read(7);
        if (read()) loudness();
        auto drc = sized_region(5);
        drc.drc_frame(input, independent, audio, frame_length, config.presentation_drc);
        if (drc.bits.remaining_bits()) throw "AC-4 DRC metadata length mismatch"sv;
        if (groups > 1) {
            // §6.3.3.1.22–24. Absent gains mean 0 dB for this frame.
            auto& gains = config.group_gains_db;
            if (gains.size() != groups) gains.assign(groups, 0.0);
            if (!read()) gains.assign(groups, 0.0);
            else if (!read()) { // b_keep
                for (auto& gain : gains) {
                    const auto code = read(6);
                    gain = code == 63 ? -std::numeric_limits<double>::infinity() : -0.25 * code;
                }
            }
            input.group_gains_db = gains;
        }
        if (read()) { // b_associated, §6.3.3.1.25–26 and Part 1 §4.3.12.4.
            const auto scale = [&] {
                if (!read()) return 0.0;
                const auto code = read(8);
                return code == 255 ? -std::numeric_limits<double>::infinity() : -0.3 * code;
            };
            auto& associated = input.associated.emplace();
            associated.scale_main_db = scale();
            associated.scale_main_centre_db = scale();
            associated.scale_main_front_db = scale();
            if (read()) {
                const auto code = read(8);
                if (code >= 0xf0) throw "invalid AC-4 pan_associated"sv;
                associated.pan_degrees = 1.5 * code;
            }
        }
        if (mode >= 3 || audio.ajoc_static_downmix)
            stereo_mix(channel_lfe(audio) || audio.lfe, false);
        const bool objects = mode == -1 && read(); // b_obj_loud_corr
        const bool surround = mode > 4 || objects;
        const bool immersive = surround && read();
        if (mode > 1 || objects) {
            optional(5); // LoRo
            optional(5); // LtRt
        }
        if (surround) optional(5); // 5.X
        if (immersive) {
            optional(5); // 5.X.2
            optional(5); // 7.X
            if (objects) {
                optional(5); // 7.X.4
                optional(5); // 7.X.2
                optional(5); // 5.X.4
            }
        }
        if (audio.ajoc_static_downmix) {
            optional(5); // Core 5.X.
            optional(10); // Core LoRo and LtRt.
        }
        if (objects) optional(5); // 9.X.4
        end_of_substream();
    }

    // Part 1 table 66 and Part 2 §6.2.7.1. Only substream version 0
    // includes drc_frame in the audio tool region.
    void audio_metadata(InputMetadata& input, const Ac4Audio& audio, std::optional<unsigned> classifier,
                        unsigned frame_length, bool size_present, ToolConfig& config) {
        basic_metadata(input, audio);
        extended_metadata(audio, classifier);
        const bool independent = audio.independent_mask != 0;
        auto tools = sized_region(7);
        if (syntax != Syntax::grouped_v1)
            tools.drc_frame(input, independent, audio, frame_length, config.audio_drc);
        if (independent) config.dialogue.reset();
        input.dialogue = tools.read();
        if (input.dialogue) tools.dialogue(audio.channel_count, independent, config);
        if (tools.bits.remaining_bits()) throw "AC-4 tool metadata length mismatch"sv;
        if (read()) input.emdf_payloads = emdf();
        // A single implicitly sized substream shares its span with fill_area.
        if (size_present) end_of_substream();
    }
};
} // namespace

InputMetadata read_metadata(std::span<const std::uint8_t> data, const Ac4Audio& audio,
                            std::optional<unsigned> classifier, unsigned frame_length,
                            bool size_present, ToolConfig& config) {
    auto next = config;
    InputMetadata input;
    Metadata{{BitReader(data)}, Syntax::part1}.audio_metadata(
        input, audio, classifier, frame_length, size_present, next);
    config = next;
    return input;
}

InputMetadata read_grouped_metadata(std::span<const std::uint8_t> presentation,
                                    std::span<const std::uint8_t> metadata,
                                    bool pres_independent, const Ac4Audio& audio,
                                    std::optional<unsigned> classifier, unsigned frame_length, ToolConfig& config,
                                    const Ac4Audio* shape, unsigned substream_groups) {
    auto next = config;
    InputMetadata input, substream;
    // Part 2 §§4.8.5.2 and 4.8.6 select the presentation's dialnorm and
    // drc_frame. Inline DRC has its own configuration clocked by b_audio_ndot.
    Metadata{{BitReader(presentation)}, Syntax::presentation}.presentation(
        input, pres_independent, shape ? *shape : audio, frame_length, next, substream_groups);
    const auto syntax = audio.substream_version ? Syntax::grouped_v1 : Syntax::grouped_v0;
    Metadata{{BitReader(metadata)}, syntax}.audio_metadata(substream, audio, classifier, frame_length, true, next);
    input.dialogue = substream.dialogue;
    input.emdf_payloads = substream.emdf_payloads;
    config = next;
    return input;
}

InputMetadata read_audio_metadata(std::span<const std::uint8_t> metadata, const Ac4Audio& audio,
                                  std::optional<unsigned> classifier, unsigned frame_length, ToolConfig& config) {
    auto next = config;
    InputMetadata substream;
    const auto syntax = audio.substream_version ? Syntax::grouped_v1 : Syntax::grouped_v0;
    Metadata{{BitReader(metadata)}, syntax}.audio_metadata(substream, audio, classifier, frame_length, true, next);
    config = next;
    return {.dialogue = substream.dialogue, .emdf_payloads = substream.emdf_payloads};
}

} // namespace ooa::ac4
