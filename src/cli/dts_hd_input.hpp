// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mp4_edits.hpp"
#include "timed_audio.hpp"

#include <ooa/ooa.h>
#include <deque>
#include <vector>

namespace cli {

enum class DtsHdKind { objects, hra, express, xll, core, dual_mono, es, x96, ma, fixed_heights, mix, pending_xll,
                       pending_core, directory };

// Timing comes from the coded AU, independently of the requested reader.
// A multi-asset directory uses ExSS ticks until a presentation is selected.
// Zero rate and frames indicate inherited ExSS static fields.
struct DtsHdUnit {
    size_t bytes;
    unsigned rate, frames, channels;
    DtsHdKind kind;
    bool buffered_xll{};
    unsigned presentations{}, channel_mask{};
    bool core_clock{}; // Standalone Core can terminate between two ordinary AU boundaries.
    unsigned core_rate{}, core_frames{}, construction{};
    unsigned asset_index{}, asset_mask{};
    std::optional<DtsSampleEntry> directory_entry{};
    bool split_core{}, incompatible_core{}, mix_preroll{};
    unsigned pending_mix_cores{};
    bool requires_presentation() const { return directory_entry.has_value(); }
    bool needs_core_clock(DtsHdKind selected) const {
        return split_core && (construction == 20 || construction == 21) &&
               (selected == DtsHdKind::core || selected == DtsHdKind::dual_mono);
    }
    bool needs_mix_preroll(const std::filesystem::path &path, std::optional<unsigned> stream) const;
    unsigned samples_at(unsigned rate, unsigned nominal) const;
    unsigned output_rate(DtsHdKind selected) const {
        if (selected == DtsHdKind::x96 && construction == 16) return 2 * core_rate;
        return core_rate && (selected == DtsHdKind::core || selected == DtsHdKind::es) ? core_rate : rate;
    }
};
DtsHdUnit dts_hd_unit(std::span<const uint8_t> bytes, std::optional<unsigned> presentation = {});
// Resolve AMODE and the compatible sample rate only after the entire
// embedded Core has arrived. Keep the playback cursor at its first AU.
struct DtsCoreFormat {
    unsigned rate;
    DtsHdKind kind;
    bool xll_preroll;
};
DtsCoreFormat first_core_format(const std::filesystem::path &path, std::optional<unsigned> stream,
                                std::optional<unsigned> presentation, std::optional<unsigned> mix_asset = {});
// Measure the prefix on the lossless clock, before edits. An edit can
// already exclude every compatible-only sample from the presentation.
struct DtsXllStart {
    DtsHdKind kind{};
    uint64_t units{}, bytes{};
    int64_t samples{};
    bool audible{}, inside_core{};
};
DtsXllStart first_xll_presentation(const std::filesystem::path &path, std::optional<unsigned> stream,
                                   std::optional<unsigned> presentation, DtsHdKind kind);

// The demuxer counts complete AUs before distributing Matroska padding.
// The scene reader consumes one AU at a time, keeping the packet location
// separate from the byte-stream and PCM clocks.
class DtsHdInput {
  public:
    DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream,
               std::optional<unsigned> presentation = {}, std::optional<DtsHdKind> selected = {});
    unsigned sample_rate() const { return input_.sample_rate(); }
    bool needs_xll_preroll(DtsHdKind selected, const DtsXllStart *start = nullptr) const {
        if (selected == DtsHdKind::mix) return mix_preroll_;
        if (!pending_xll_) return false;
        // A Core period can change before the XLL is due. A change of
        // element set or layout is possible only at a delivery boundary.
        const bool grouped = start ? start->inside_core : embedded_core_;
        if (selected == DtsHdKind::objects) return grouped;
        if (selected == DtsHdKind::ma) return rate_change_ || (grouped && incompatible_core_);
        return selected == DtsHdKind::fixed_heights;
    }
    std::span<const uint8_t> next();
    const TimedAudioInput &container() const { return input_; }
    std::span<const uint8_t> packet() const { return packet_; }
    uint64_t packet_count() const { return packets_; }
    size_t packet_offset() const { return offset_; }
    uint64_t source_offset() const;
    // Catalogue probes can retry the same AU with another reader.
    std::span<const uint8_t> retry();
    struct Origin {
        uint64_t source, packet, offset;
        int64_t position, pts;
    };
    // Queue each regular AU. A frame can consume several AUs and arrive
    // while the decoder owns the following group, or during drain.
    void queue_current();
    Origin deliver(const ooa_frame_info &info, unsigned aus, bool probe_clock = false);
    std::optional<uint64_t> map_byte(uint64_t byte) const;
    const std::vector<Window> &windows() const { return windows_; }

  private:
    struct PacketCounter;
    struct Interval {
        unsigned bytes, frames; // An AU fits inside one AVPacket (signed 32-bit size).
    };
    struct Pending {
        Origin origin;
        uint64_t byte;
        unsigned frames;
        std::vector<Window> windows;
    };
    bool pending_xll_{}, embedded_core_{}, rate_change_{}, incompatible_core_{}, mix_preroll_{};
    unsigned frames_{};
    std::deque<Interval> intervals_;
    std::deque<Pending> pending_;
    TimedAudioInput input_;
    std::span<const uint8_t> packet_, remaining_;
    size_t offset_{};
    uint64_t packets_{}, elementary_{};
    int64_t samples_{};
    std::vector<Window> windows_;
};

} // namespace cli
