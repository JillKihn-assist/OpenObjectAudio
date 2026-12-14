// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_probe.hpp>

#include "uhd_fields.hpp"

namespace ooa {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Status = DtsProbeStatus;
using dts::variable;

// Tables 6-12 and 6-20. A full channel-based mix has one presentation,
// no dependencies, one metadata chunk on sync, and one audio chunk per frame.
std::string_view sync_fields(BitReader& bits, DtsUhdFrame& frame) noexcept {
    std::uint64_t base, periods, clock, time_code, rate_shift;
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
    const auto ftoc = dts::read_ftoc(bytes, bits, dts::UhdMix::full_channel, sample_rate != 0);
    if (ftoc.required) return incomplete(ftoc.required);
    if (!ftoc.error.empty()) return invalid(ftoc.error);
    DtsUhdFrame frame;
    frame.sync_frame = ftoc.sync;
    frame.ftoc_bytes = ftoc.size;
    if (frame.sync_frame) {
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
