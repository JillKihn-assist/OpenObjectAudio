// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/decoder_session.hpp>
#include <ooa/eac3_stream_framer.hpp>

#include <limits>

namespace ooa::session_detail {

struct GroupTime {
    std::uint64_t offset{};
    std::optional<DecoderTime> pts, dts;
};

struct AccessUnit {
    std::vector<std::uint8_t> bytes;
    std::uint64_t offset{};
    std::vector<GroupTime> times; // Only explicitly timestamped primary group starts.
};

// TS 102 366 F.2: at most six one-block time groups, each with eight
// independent streams of up to nine syncframes of up to 2048 words.
constexpr std::size_t max_au_bytes = 6 * 8 * 9 * 4096;

class StreamAssembly {
public:
    bool valid_anchor(const DecoderInput& input) const noexcept {
        if (!input.pts && !input.dts) return true;
        if (fragment) return false;
        const auto prefix = parse_eac3_syncframe_header(input.bytes);
        return prefix.error == Eac3Error::truncated_header ||
               (prefix.error == Eac3Error::none && primary(prefix.header));
    }

    DecoderPushResult push(const DecoderInput& input, std::uint64_t origin,
                           std::optional<AccessUnit>& ready, DecoderDiagnostic& diag) {
        if (!stream_start) stream_start = origin;
        if (!fragment) {
            frame_pts = input.pts;
            frame_dts = input.dts;
        }
        std::size_t used = 0;
        while (used < input.bytes.size()) {
            const auto f = framer.push(input.bytes.subspan(used));
            used += f.consumed_bytes;
            const auto source = *stream_start + f.byte_offset;
            if (f.status == Eac3FramingStatus::error) {
                set_error(diag, f.error, source);
                return {diag.status, used};
            }
            fragment = f.status == Eac3FramingStatus::need_input;
            if (fragment) break;
            const auto& h = f.frame.header;
            const bool is_primary = primary(h);
            if (is_primary && blocks == 6) {
                ready.emplace(std::move(current));
                current = {};
                blocks = 0;
            }
            const bool timestamped = frame_pts || frame_dts;
            if (!is_primary && (current.bytes.empty() || timestamped)) {
                set_error(diag, Eac3Error::invalid_substream_order, source);
                return {diag.status, used};
            }
            if (current.bytes.empty()) current.offset = source;
            if (is_primary) blocks += h.audio_blocks;
            if (blocks > 6) {
                set_error(diag, Eac3Error::invalid_block_count, source);
                return {diag.status, used};
            }
            if (f.frame.bytes.size() > max_au_bytes - current.bytes.size()) {
                diag.status = DecoderStatus::limit_exceeded;
                diag.stage = DecoderStage::framing;
                diag.byte_offset = source;
                return {diag.status, used};
            }
            try {
                if (timestamped) current.times.push_back({source, frame_pts, frame_dts});
                current.bytes.insert(current.bytes.end(), f.frame.bytes.begin(), f.frame.bytes.end());
            } catch (const std::bad_alloc&) {
                diag.status = DecoderStatus::out_of_memory;
                diag.stage = DecoderStage::framing;
                diag.byte_offset = source;
                return {diag.status, used};
            }
            frame_pts.reset();
            frame_dts.reset();
            if (ready) break;
        }
        return {DecoderStatus::ok, used};
    }

    DecoderStatus finish(std::optional<AccessUnit>& ready, DecoderDiagnostic& diag) {
        const auto f = framer.finish();
        const auto offset = stream_start.value_or(0) + f.byte_offset;
        if (f.status == Eac3FramingStatus::error) {
            set_error(diag, f.error, offset);
            return diag.status;
        }
        if (current.bytes.empty()) return DecoderStatus::end;
        if (blocks != 6) {
            set_error(diag, Eac3Error::invalid_block_count, offset);
            diag.status = DecoderStatus::truncated;
            return diag.status;
        }
        ready.emplace(std::move(current));
        current = {};
        blocks = 0;
        return DecoderStatus::ok;
    }

private:
    Eac3StreamFramer framer;
    AccessUnit current;
    std::optional<std::uint64_t> stream_start;
    std::optional<DecoderTime> frame_pts, frame_dts;
    unsigned blocks{};
    bool fragment{};

    static bool primary(const Eac3SyncframeHeader& h) noexcept {
        return h.stream_type != Eac3StreamType::dependent && h.substream_id == 0;
    }
    static void set_error(DecoderDiagnostic& diag, Eac3Error error, std::uint64_t offset) noexcept {
        diag.status = DecoderStatus::corrupt;
        if (error == Eac3Error::truncated_header || error == Eac3Error::truncated_frame)
            diag.status = DecoderStatus::truncated;
        if (error == Eac3Error::unsupported_bitstream_id)
            diag.status = DecoderStatus::unsupported;
        diag.stage = DecoderStage::framing;
        diag.byte_offset = offset;
        diag.detail = static_cast<int>(error);
    }
};
} // namespace ooa::session_detail
