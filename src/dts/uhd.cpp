// SPDX-License-Identifier: Apache-2.0
#include <ooa/bit_reader.hpp>
#include <ooa/dts_uhd_probe.hpp>

#include "crc.hpp"

#include <array>
#include <optional>

namespace ooa {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Status = DtsProbeStatus;

// ETSI TS 103 491 V1.2.1 §5.2.3.1. Prefixes 0, 10, 110, 111 select
// consecutive ranges. Each preceding range contributes its full capacity.
std::optional<unsigned> variable(BitReader& bits, std::array<unsigned, 4> widths) noexcept {
    unsigned offset = 0;
    unsigned tier = 0;
    std::uint64_t value;
    while (tier < 3) {
        if (!bits.read(1, value)) return {};
        if (!value) break;
        offset += 1U << widths[tier];
        ++tier;
    }
    if (!bits.read(widths[tier], value)) return {};
    return offset + static_cast<unsigned>(value);
}

// Tables 6-12 and 6-20. A full channel-based mix has one presentation,
// no dependencies, one metadata chunk on sync, and one audio chunk per frame.
std::string_view sync_fields(BitReader& bits, DtsUhdFrame& frame) noexcept {
    std::uint64_t full_mix, base, periods, clock, time_code, rate_shift;
    if (!bits.read(1, full_mix)) return "short_dts_uhd_ftoc";
    if (!full_mix) return "unsupported_dts_uhd_mix";
    if (!bits.read(2, base) || !bits.read(3, periods) || !bits.read(2, clock) ||
        !bits.read(1, time_code) || (time_code && !bits.skip(36)) || !bits.read(2, rate_shift))
        return "short_dts_uhd_ftoc";

    // Type 0x01 carries a single ACE frame (§9.4.1, Annex F.2.2). Only
    // 512 cycles x 2 with an unscaled 44.1 or 48 kHz clock gives that timing.
    if (base != 0 || periods != 1 || (clock != 1 && clock != 2) || rate_shift != 0)
        return "invalid_dts_uhd_ace_timing";
    frame.sample_rate = clock == 1 ? 44100 : 48000;

    const auto metadata = variable(bits, {6, 9, 12, 15});
    if (!metadata) return "short_dts_uhd_ftoc";
    if (*metadata == 0 || *metadata > 32767) return "invalid_dts_uhd_metadata_size";
    const auto id = variable(bits, {2, 4, 6, 8});
    if (!id) return "short_dts_uhd_ftoc";
    if (*id != 1) return "unsupported_dts_uhd_audio_chunk";
    frame.metadata_bytes = *metadata;
    return {};
}

DtsUhdProbeResult inspect(Bytes bytes, bool at_end, unsigned sample_rate) noexcept {
    const auto invalid = [](std::string_view error) {
        return DtsUhdProbeResult{Status::error, 0, 0, error};
    };
    const auto incomplete = [&](std::size_t required) {
        if (at_end) return invalid("truncated_dts_uhd_frame");
        return DtsUhdProbeResult{Status::need_more, 0, required};
    };
    if (at_end && bytes.empty()) return {Status::end};

    BitReader bits(bytes);
    std::uint64_t word;
    if (!bits.read(32, word)) return incomplete(4);
    DtsUhdFrame frame;
    if (word == 0x40411bf2) frame.sync_frame = true;
    else if (word != 0x71c442e8) return invalid("invalid_dts_uhd_sync");
    if (!frame.sync_frame && !sample_rate) return invalid("dts_uhd_sync_required");

    const auto length = variable(bits, {5, 8, 10, 12});
    if (!length) return incomplete(6); // The complete length code fits in 15 bits.
    frame.ftoc_bytes = *length + 1;
    if (bytes.size() < frame.ftoc_bytes) return incomplete(frame.ftoc_bytes);

    // Confine navigation to the declared FTOC, excluding its trailing CRC.
    const auto ftoc_bits = frame.ftoc_bytes * 8;
    const auto overhead = bits.position() + (frame.sync_frame ? 16 : 0);
    if (ftoc_bits < overhead || !bits.limit(ftoc_bits - overhead))
        return invalid("short_dts_uhd_ftoc");
    if (frame.sync_frame) {
        if (!dts::valid_crc(bytes.first(frame.ftoc_bytes))) return invalid("dts_uhd_ftoc_crc");
        if (auto error = sync_fields(bits, frame); !error.empty()) return invalid(error);
        if (sample_rate && sample_rate != frame.sample_rate)
            return invalid("dts_uhd_sample_rate_change");
    } else {
        frame.sample_rate = sample_rate;
    }

    const auto audio = variable(bits, {9, 11, 13, 16});
    if (!audio) return invalid("short_dts_uhd_ftoc");
    if (*audio == 0 || *audio > 65535) return invalid("invalid_dts_uhd_audio_size");
    // The ACE navigation may end exactly at the CRC. Check the XLL
    // smoothing flag only if there is space for it inside the FTOC.
    if (frame.sync_frame) {
        std::uint64_t smoothing;
        if (bits.read(1, smoothing) && smoothing) return invalid("unsupported_dts_uhd_pbr");
    }
    // §6.4.17 allows reserved and alignment bits before the end of the FTOC.
    frame.samples = 1024;
    frame.audio_chunk_id = 1;
    frame.audio_bytes = *audio;
    frame.frame_bytes = frame.ftoc_bytes + frame.metadata_bytes + frame.audio_bytes;
    if (bytes.size() < frame.frame_bytes) return incomplete(frame.frame_bytes);
    return {Status::frame_ready, frame.frame_bytes, 0, {}, frame};
}

} // namespace

DtsUhdProbeResult DtsUhdProbe::probe_frame(Bytes bytes, bool at_end) noexcept {
    const auto result = inspect(bytes, at_end, sample_rate_);
    if (result.status == Status::frame_ready) sample_rate_ = result.frame.sample_rate;
    else if (result.status != Status::need_more) reset();
    return result;
}

DtsUhdProbeResult probe_dts_uhd_frame(Bytes bytes, bool at_end) noexcept {
    return inspect(bytes, at_end, 0);
}

} // namespace ooa
