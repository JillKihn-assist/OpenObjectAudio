// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private admission adapter over the unmodified Fraunhofer mpeghdec r4.0.1
// (third_party/mpeghdec). mpeghdec's public interface renders every MPEG-H
// stream to one loudspeaker layout chosen when the decoder opens; it exposes no
// pre-rendering element signals or object metadata. This adapter therefore
// delivers decoder-rendered loudspeaker PCM with the speaker identity of each
// output channel, the decoder's timing and loudness reports, and the UI
// manager's scene description and actions. It is the mpegh_mhm1_rendered_v1
// profile of docs/formats/mpegh.md, not an object adapter.

#include "ooa/speaker_layout.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

// One output channel of an mpeghdec target layout: its label in the mpeghdec
// "Loudspeaker Geometry table" and the OOA speaker it maps to, with the
// nominal MPEG-H position (upper layer at 35 degrees elevation).
struct LayoutChannel {
    std::string_view label;
    Speaker speaker;
};

// A target layout index of mpeghdec ("Loudspeaker CICP index table"; values
// up to 20 are CICP, larger ones mpeghdec's own list) with its channel order.
struct TargetLayout {
    std::int32_t index{};
    std::string_view name;
    std::vector<LayoutChannel> channels;
};

// The target layouts of the admission profile, those whose channels map onto
// OOA speaker roles: 2 (stereo), 6 (5.1), 190 (7.1), 16 (5.1+4H with U+-110),
// 144 (5.1+4H with U+-135), 19 (7.1+4H), 300 (9.1+6H). Others: nullopt.
std::optional<TargetLayout> target_layout(std::int32_t index);
std::span<const std::int32_t> profile_layouts() noexcept;
SpeakerLayout speakers(const TargetLayout& layout);

// mhm1/mha1 track of an MP4 file, read with the pinned mmtisobmff.
struct Mp4Sample {
    std::vector<std::uint8_t> bytes; // One MPEG-H access unit (MHAS packets for mhm1).
    std::uint64_t pts{};             // Track timescale.
    std::uint64_t duration{};
    bool sync{};
};

struct Mp4Edit {
    std::uint64_t segment_duration{}; // Movie timescale.
    std::int64_t media_time{};        // Track timescale; -1 marks an empty edit.
};

struct Mp4Track {
    std::string coding_name; // mhm1 or mha1.
    std::uint32_t timescale{};
    std::uint64_t duration{};  // Track timescale.
    std::uint32_t sample_rate{};
    std::vector<std::uint8_t> mha_config; // mpegh3daConfig of the 'mhaC' box (required for mha1).
    std::optional<std::uint8_t> profile_level, reference_layout;
    std::vector<Mp4Edit> edits;
    std::vector<Mp4Sample> samples;
};

enum class Mp4Status : std::uint8_t { ok, invalid_data, no_mpegh_track };
struct Mp4Result {
    Mp4Status status{Mp4Status::invalid_data};
    std::string detail;
    Mp4Track track; // The first MPEG-H track, as mpeghdec's demo selects it.
};
Mp4Result read_mpegh_mp4(std::span<const std::uint8_t> file);

// The leading fields of the first in-band mpegh3daConfig (MHAS packet type
// PACTYP_MPEGH3DACFG) of an mhm1 access unit. nullopt when the unit holds no
// configuration packet or its MHAS framing is malformed.
struct StreamConfig {
    std::uint8_t profile_level{};     // mpegh3daProfileLevelIndication: 0x10-0x14 Baseline L1-L5.
    std::uint32_t sample_rate{};
    std::uint32_t label{};            // MHAS packet label; changes with each new configuration.
    std::optional<std::uint8_t> reference_layout; // CICPspeakerLayoutIdx when speakerLayoutType is 0.
};
std::optional<StreamConfig> read_stream_config(std::span<const std::uint8_t> access_unit);

enum class Status : std::uint8_t {
    ok, need_input, invalid_argument, buffer_error, process_error, needs_restart, out_of_memory, unsupported
};
std::string_view to_string(Status status) noexcept;

// One rendered access unit: interleaved 32-bit PCM, full scale 2^31, in the
// channel order of the target layout.
struct RenderedFrame {
    std::uint32_t channels{}, samples{}, sample_rate{};
    std::uint64_t ticks{};      // Presentation time in samples of sample_rate.
    std::uint64_t pts_ns{};
    int loudness{-1};           // Output loudness in -0.25 LU steps; -1 without metadata.
    bool concealed{};
    std::vector<std::int32_t> pcm;
};

// The parameters mpeghdecoder_setParam accepts (MPEG-D DRC and loudness).
enum class Parameter : std::uint8_t { target_loudness, drc_effect, boost, attenuation, album_mode };

class RenderedDecoder {
public:
    // nullptr when mpeghdec refuses the layout index.
    static std::unique_ptr<RenderedDecoder> create(std::int32_t target_index);
    ~RenderedDecoder();
    RenderedDecoder(const RenderedDecoder&) = delete;
    RenderedDecoder& operator=(const RenderedDecoder&) = delete;

    // Raw mpegh3daConfig for mha1 streams. An mhm1 stream carries its
    // configuration in band: giving mpeghdec the 'mhaC' record of such a track
    // as well makes it accept every access unit and output nothing.
    Status set_mha_config(std::span<const std::uint8_t> config);
    // set_mha_config for mha1/mha2 tracks, nothing for mhm1/mhm2.
    Status configure(const Mp4Track& track);
    Status set_parameter(Parameter parameter, int value);
    // One access unit with its presentation time; decodes what it can.
    Status push(std::span<const std::uint8_t> access_unit, std::uint64_t pts, std::uint32_t timescale);
    // ok with one frame, or need_input.
    Status receive(RenderedFrame& frame);
    // End of stream: makes the remaining output available to receive.
    Status finish();
    // Seek: discards all pending input and output.
    Status reset();

private:
    explicit RenderedDecoder(void* handle);
    void* handle_;
    std::vector<std::int32_t> scratch_;
};

enum class UiStatus : std::uint8_t { ok, not_allowed, invalid, parse_error, no_valid_data, failed };

// The mpeghdec UI manager for mhm1 (MHAS) streams: it reads the audio scene
// (presets, switch groups, element properties) from each access unit and
// inserts the host's actions as MHAS packets before the decoder sees them.
class UiManager {
public:
    static std::unique_ptr<UiManager> create();
    ~UiManager();
    UiManager(const UiManager&) = delete;
    UiManager& operator=(const UiManager&) = delete;

    // Per access unit, in this order: feed() it, read scene(), apply() the
    // host's ActionEvent messages, then update() rewrites the same bytes with
    // the UI and DRC packets the decoder is to act on.
    UiStatus feed(std::span<const std::uint8_t> access_unit);
    UiStatus apply(std::string_view action_xml);
    UiStatus update(std::vector<std::uint8_t>& access_unit);
    // The AudioSceneConfig XML after the last feed(); nullopt when it has not
    // changed since the previous call and force is false.
    std::optional<std::string> scene(bool force);

private:
    explicit UiManager(void* handle);
    void* handle_;
    std::vector<std::uint8_t> fed_;
};

} // namespace ooa::mpegh
