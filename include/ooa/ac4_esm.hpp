// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa {

// One payload of an emdf_payloads_substream (TS 103 190-1 tables 18 and 79).
// The payload bytes need not be byte aligned in the substream. data_bit is
// the MSB-first bit position of emdf_payload_byte[0] and data a copy.
struct Ac4EmdfPayload {
    std::uint64_t id{};
    std::optional<unsigned> sample_offset{}, duration{}, group_id{};
    std::optional<std::uint8_t> codec_data{};
    bool discard_unknown{};
    std::optional<bool> frame_aligned{};
    bool create_duplicate{}, remove_duplicate{};
    std::optional<unsigned> priority{}, proc_allowed{};
    std::size_t data_bit{};
    std::vector<std::uint8_t> data{};
};

struct Ac4EmdfPayloads {
    std::string_view error{}; // Empty on success. Static lifetime.
    std::vector<Ac4EmdfPayload> payloads{};
};

// Reads payloads up to the terminating ID 0. Bytes after the byte
// alignment that follows the terminator are not interpreted.
[[nodiscard]] Ac4EmdfPayloads parse_ac4_emdf_payloads(std::span<const std::uint8_t> substream);

// Offline elementary stream multiplexing (TS 103 190-2 §5.1.2) for AC-4
// elementary streams demultiplexed from one MPEG-2 transport stream.
// The host has already resolved which PIDs belong to the programme. The
// assembler aligns their frames by PES time, collects the substreams of
// one selected presentation and the independent EMDF substreams of the
// same instant, and never carries data from one instant to another.
enum class Ac4EsmRole : std::uint8_t {
    audio, // Carries substream groups of the selected presentation. The first is primary.
    emdf,  // Carries EMDF-only presentations (configuration 6) for the selection.
};

struct Ac4EsmOptions {
    unsigned presentation_id{};    // presentation_id of an ac4_presentation_v1_info.
    std::size_t window_frames{8};  // Pending primary frames held for reordering, 1–64.
};

struct Ac4EsmPart {
    unsigned pid{}, substream_index{}; // Index into that stream's own substream table.
    std::vector<std::uint8_t> bytes{};  // One complete substream.
    std::size_t audio_offset{}, audio_bytes{}; // Audio substreams only, relative to bytes.
};

struct Ac4EsmGroup {
    unsigned role{}; // Position in the presentation's group order.
    unsigned pid{};  // Stream with b_substreams_present for this group.
    Ac4Group description{}; // As signalled there. Indices refer to that stream.
    std::vector<Ac4EsmPart> audio{}; // Description order, rate_factor parts each.
    std::vector<Ac4EsmPart> hsf{};
    std::optional<Ac4EsmPart> oamd{};
    bool independent{}; // All audio and the OAMD of this group decode without history.
};

struct Ac4EsmEmdf {
    Ac4EsmPart part{};
    std::vector<Ac4EmdfPayload> payloads{}; // Bit positions relative to part.bytes.
};

struct Ac4EsmUnit {
    std::int64_t pts{};       // Unwrapped 90 kHz time of the primary frame.
    std::uint64_t segment{};  // Increments at every discontinuity.
    Ac4Frame frame{};         // Primary frame header.
    std::optional<std::uint16_t> program_id{};
    Ac4Presentation presentation{}; // Primary description. Indices refer to the primary.
    std::optional<Ac4EsmPart> presentation_substream{};
    std::vector<Ac4EsmGroup> groups{}; // Role order.
    std::vector<Ac4EsmEmdf> emdf{};    // Only substreams of this instant.
    std::vector<unsigned> missing{};   // Registered PIDs absent at this instant.
    bool independent{}; // Presentation substream and every group decode without history.
};

enum class Ac4EsmEventKind : std::uint8_t {
    invalid,       // A frame or PES payload could not be used. See reason.
    duplicate,     // Identical frame for an instant already held or delivered.
    late,          // Different frame for an instant already delivered.
    conflict,      // Different frames for one pending instant. The instant is dropped.
    stale,         // Frame of a non-primary PID matched no primary frame in the window.
    gap,           // An instant without a deliverable presentation. See reason.
    restart,       // Instant withheld until the affected groups decode independently.
    missing_emdf,  // Unit delivered without the EMDF of a registered PID.
    discontinuity, // New segment. Pending instants were flushed first.
};

struct Ac4EsmEvent {
    Ac4EsmEventKind kind{};
    std::optional<unsigned> pid{};
    std::int64_t pts{};
    std::string_view reason{}; // Static lifetime.
};

struct Ac4EsmOutput {
    std::vector<Ac4EsmUnit> units{};   // Time order within a segment.
    std::vector<Ac4EsmEvent> events{}; // Order of detection.
    std::string_view error{};          // Misuse of the API. Nothing was consumed.
};

// Worker-thread, offline use. Register every PID before the first push.
class Ac4EsmAssembler {
public:
    explicit Ac4EsmAssembler(Ac4EsmOptions options = {});
    [[nodiscard]] std::string_view add_stream(unsigned pid, Ac4EsmRole role);
    // One PES payload of one or more complete sync frames (TS 103 190-2
    // D.2.2). pts is the 33-bit PES PTS of the first frame. Set
    // discontinuity when the transport signals a timebase change.
    [[nodiscard]] Ac4EsmOutput push(unsigned pid, std::uint64_t pts,
                                    std::span<const std::uint8_t> pes, bool discontinuity = false);
    // Delivers or reports all pending instants and drops held frames.
    [[nodiscard]] Ac4EsmOutput finish();
    // Forget all timing and history. Keeps the registered PIDs.
    void reset() noexcept;

private:
    struct Frame {
        std::int64_t pts{};
        std::uint64_t hash{};
        Ac4Inspection info{};
        std::vector<std::uint8_t> bytes{};
        bool conflict{}; // Conflicting payloads before the primary arrived.
    };
    struct Stream {
        unsigned pid{};
        Ac4EsmRole role{};
        std::optional<std::int64_t> last_pts{};
        std::deque<Frame> held{};
        bool awaiting_cut{}; // This PID signalled the next segment before the primary.
    };
    struct Slot {
        std::int64_t pts{};
        std::vector<std::optional<Frame>> frames{}; // Per registered stream.
        std::string_view failure{};
    };
    struct Delivered {
        std::int64_t pts{};
        std::vector<std::uint64_t> hashes{}; // Zero where the stream was absent.
    };
    struct Role {
        unsigned pid{}, sequence{};
        Ac4Group source{};
    };
    struct Range {
        std::int64_t first{}, last{};
    };

    void frame(std::size_t stream, std::int64_t pts, Ac4Inspection info,
               std::span<const std::uint8_t> bytes, bool discontinuity, Ac4EsmOutput& out);
    bool matches_segment(std::size_t stream, const Frame& frame, Ac4EsmOutput& out);
    void attach(Slot& slot, std::size_t stream, Frame frame, Ac4EsmOutput& out);
    bool delivered(std::size_t stream, const Frame& frame, Ac4EsmOutput& out);
    void drain(bool force, Ac4EsmOutput& out);
    void emit(Slot slot, Ac4EsmOutput& out);
    void begin_segment(std::int64_t pts, Ac4EsmOutput& out);
    void prune(Ac4EsmOutput& out);
    [[nodiscard]] std::int64_t unwrap(std::uint64_t pts, std::optional<std::int64_t> reference) const noexcept;
    [[nodiscard]] std::int64_t tolerance() const noexcept;
    [[nodiscard]] std::int64_t duration() const noexcept;

    Ac4EsmOptions options_{};
    std::vector<Stream> streams_{};
    std::deque<Slot> pending_{};
    std::deque<Delivered> recent_{};
    std::vector<Role> roles_{};
    std::optional<Ac4Frame> clock_{};
    std::optional<std::int64_t> last_emitted_{};
    std::optional<unsigned> last_sequence_{};
    std::optional<std::uint16_t> program_id_{};
    std::optional<Range> segment_range_{}, previous_range_{};
    std::size_t segment_frames_{}; // Primary frames accepted in this segment.
    std::optional<unsigned> presentation_source_{};
    bool started_{};
    std::uint64_t segment_{};
};

} // namespace ooa
