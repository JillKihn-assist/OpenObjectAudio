// SPDX-License-Identifier: Apache-2.0
#pragma once

// Experimental Dolby TrueHD (MLP FBA/FBB) adapter over the truehd 0.9.0 crate,
// built only with OOA_TRUEHD=ON (target ooa_truehd_adapter). Base PCM, the
// object presentation's object signals and their native OAMD are delivered
// with sample timing; no renderer consumes TrueHD objects yet.

#include <ooa/oamd.hpp>
#include <ooa/scene_frame.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ooa {

// Channel labels as the truehd crate reports them, one per labelled PCM channel.
enum class TrueHdChannel : std::uint8_t {
    L, R, C, LFE, Ls, Rs, Tfl, Tfr, Tsl, Tsr, Tbl, Tbr, Lsc, Rsc, Lb, Rb, Cb, Tc, Lsd, Rsd, Lw, Rw, Tfc, LFE2
};

// The decoder channel modifier of a two-channel presentation.
enum class TrueHdTwoChannelMode : std::uint8_t { stereo, lt_rt, binaural, dual_mono_or_reserved };

enum class TrueHdStatus {
    ok,
    need_input,
    end_of_stream,
    invalid_argument,
    corrupt,          // Sync, parity, CRC, syntax or (strict) lossless_check or consistency failure.
    truncated,        // finish() with a partial access unit buffered.
    failed,           // An earlier error stands until reset().
    finished,         // push() after finish().
    dependency_error  // The truehd crate panicked; the decoder is failed.
};

struct TrueHdConfig {
    // Requested presentation 0 to 3 (2, 6, 8 and 16 channels); 3 carries objects.
    // A stream without it resolves to its highest available presentation.
    unsigned presentation{3};
    // Fail on the truehd crate's parser and decoder warnings, which makes every
    // restart header's lossless_check (computed by the encoder from its input)
    // and every stream consistency check a hard check.
    bool strict_lossless{true};
};

// The 16-channel presentation as the latest major sync declares it.
struct TrueHdObjectPresentation {
    bool dynamic_only{}, lfe_present{}, lfe_only{};
    unsigned content_description{}, isf{}, channel_assignment{};
};

struct TrueHdAccessUnit {
    std::uint64_t index{};       // Zero-based within the bytes pushed since reset.
    std::uint64_t byte_offset{}; // From the first byte pushed since reset.
    unsigned presentation{};     // Effective presentation.
    bool major_sync{};
    bool configuration_changed{}; // Starts a new epoch.
    // Restates time already decoded (after a seamless branch); the crate advises
    // discarding it. Its PCM is not delivered and the timeline does not advance.
    bool duplicate{};
    // Samples missing ahead of this access unit by its restart timing; not inserted.
    std::uint32_t gap_before{};
};

// How a native OAMD slot of the object presentation is bound to a PCM plane.
enum class TrueHdBindingStatus {
    bound,
    not_object_presentation, // Effective presentation is not 3.
    channel_based,           // Presentation 3 without objects; the bed is all there is.
    awaiting_metadata,       // Objects declared, no OAMD payload since the stream (re)started.
    metadata_error,          // OOA's OAMD parser rejected the latest payload.
    channel_count_mismatch,  // OAMD object count differs from the PCM channel count.
    bed_mismatch,            // OAMD bed slots differ from the labelled channels or the major sync.
    unsupported_program      // ISF, several bed instances or a reserved program category.
};

struct TrueHdBoundSlot {
    OamdSlot slot;
    std::size_t plane{}; // PCM channel index.
    SignalId signal{};   // The plane's ID in TrueHdFrame::scene.
};

// One OAMD evolution payload (ID 11) with its native parse and binding.
struct TrueHdMetadata {
    std::uint64_t access_unit{}, byte_offset{}; // Carrying access unit.
    std::uint64_t epoch{};
    std::optional<std::uint32_t> evolution_sample_offset, evolution_duration;
    // Carrier start on the accepted timeline plus the evolution sample offset. Update u
    // starts at applies_at + native object element's updates[u].start_sample.
    std::int64_t applies_at{};
    OamdError parse_error{};
    OamdFrame native; // OOA's own parse; owns the payload bytes.
    TrueHdBindingStatus binding{};
    std::vector<TrueHdBoundSlot> slots; // native.program.slots order when bound.
};

struct TrueHdFrame {
    TrueHdAccessUnit access_unit;
    // Native PCM as float, each 24-bit sample divided by 2^23 (exact). One plane
    // per channel with ID channel + 1; a DirectSpeakers bed (element 1) covers the
    // labelled channels when every label has a speaker role and a two-channel
    // presentation is stereo. Null for a duplicate access unit.
    std::shared_ptr<const SceneFrame> scene;
    std::vector<TrueHdChannel> labels;
    std::optional<TrueHdTwoChannelMode> two_channel_mode;
    std::optional<TrueHdObjectPresentation> object_presentation;
    // Payloads carried by this access unit, in stream order.
    std::vector<std::shared_ptr<const TrueHdMetadata>> payloads;
    // The latest payload received at or before this access unit in this epoch.
    std::shared_ptr<const TrueHdMetadata> metadata;
    TrueHdBindingStatus binding{};
};

struct TrueHdResult {
    TrueHdStatus status{};
    std::shared_ptr<const TrueHdFrame> frame; // Present for ok.
};

// Serial worker. push() accepts any fragment and decodes every access unit it
// completes; receive() hands them over in order. Decoding starts at the first
// major sync in the input: a host seeks by pushing from a major sync's offset
// after reset(). Errors are final until reset().
class TrueHdDecoder {
public:
    [[nodiscard]] static std::unique_ptr<TrueHdDecoder> create(TrueHdConfig config = {});
    ~TrueHdDecoder();
    TrueHdDecoder(const TrueHdDecoder&) = delete;
    TrueHdDecoder& operator=(const TrueHdDecoder&) = delete;

    [[nodiscard]] TrueHdStatus push(std::span<const std::uint8_t> bytes);
    [[nodiscard]] TrueHdStatus finish();
    [[nodiscard]] TrueHdResult receive();
    void reset() noexcept;
    // Diagnostic from the truehd crate for the last error; empty without one.
    [[nodiscard]] std::string last_error() const;

private:
    struct State;
    explicit TrueHdDecoder(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

[[nodiscard]] std::optional<SpeakerRole> truehd_speaker_role(TrueHdChannel channel) noexcept;

} // namespace ooa
