// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_directory.hpp>

#include "uhd_fields.hpp"

#include <bit>
#include <utility>

namespace ooa {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Status = DtsProbeStatus;
using dts::variable;
constexpr std::string_view short_ftoc = "short_dts_uhd_ftoc";

// ETSI TS 103 491 V1.2.1 Tables 6-12 to 6-14.
std::string_view sync_fields(BitReader& bits, DtsUhdDirectory& frame) noexcept {
    std::uint64_t short_version, version;
    if (!bits.read(1, short_version) || !bits.read(short_version ? 6 : 12, version))
        return short_ftoc;
    if (version >> (short_version ? 3 : 6)) return "unsupported_dts_uhd_version";

    constexpr unsigned durations[] = {512, 480, 384};
    constexpr unsigned rates[] = {32000, 44100, 48000};
    std::uint64_t base, periods, clock, timed, code, shift, limits;
    if (!bits.read(2, base) || !bits.read(3, periods) || !bits.read(2, clock) ||
        !bits.read(1, timed) || (timed && !bits.read(36, code)) ||
        !bits.read(2, shift) || !bits.skip(1) || !bits.read(1, limits)) return short_ftoc;
    if (base == 3 || clock == 3) return "invalid_dts_uhd_timing";
    if (timed) frame.time_code = code;
    frame.clock_rate = rates[clock];
    frame.frame_duration = durations[base] * static_cast<unsigned>(periods + 1);
    frame.sample_rate = frame.clock_rate << shift;
    frame.interactive_limits = limits != 0;

    return {};
}

// Tables 6-15 to 6-17. Read every dependency in increasing wire index,
// first the list flags for this presentation, then the lists themselves.
std::string_view read_presentations(BitReader& bits, DtsUhdDirectory& frame) {
    if (frame.sync_frame) {
        const auto count = variable(bits, {0, 2, 4, 5});
        if (!count) return short_ftoc;
        if (*count >= 32) return "invalid_dts_uhd_presentation_count";
        frame.presentations.resize(*count + 1);
    }
    for (unsigned i = 0; i < frame.presentations.size(); ++i) {
        auto& presentation = frame.presentations[i];
        if (frame.sync_frame) {
            std::uint64_t selectable, dependencies;
            if (!bits.read(1, selectable)) return short_ftoc;
            presentation.selectable = selectable != 0;
            if (!selectable) continue;
            if (!bits.read(i, dependencies)) return short_ftoc;
            presentation.dependencies = static_cast<std::uint32_t>(dependencies);
            for (auto mask = presentation.dependencies; mask; mask &= mask - 1) {
                std::uint64_t present;
                if (!bits.read(1, present)) return short_ftoc;
                if (present) presentation.explicit_lists |= 1u << std::countr_zero(mask);
            }
        }
        for (auto mask = presentation.explicit_lists; mask; mask &= mask - 1) {
            if (!frame.sync_frame) {
                std::uint64_t update;
                if (!bits.read(1, update)) return short_ftoc;
                if (!update) continue;
            }
            const auto objects = variable(bits, {4, 8, 16, 32});
            if (!objects) return "invalid_dts_uhd_explicit_object_list";
            presentation.object_masks[std::countr_zero(mask)] = *objects;
        }
    }
    return {};
}

} // namespace

DtsUhdDirectoryResult DtsUhdDirectoryProbe::probe_frame(Bytes bytes, bool at_end) {
    const auto invalid = [&](std::string_view error) {
        reset();
        return DtsUhdDirectoryResult{Status::error, 0, 0, error};
    };
    const auto incomplete = [&](std::size_t required) {
        if (at_end) return invalid("truncated_dts_uhd_frame");
        return DtsUhdDirectoryResult{Status::need_more, 0, required};
    };
    if (at_end && bytes.empty()) {
        reset();
        return {Status::end};
    }

    BitReader bits(bytes);
    const auto ftoc = dts::read_ftoc(bytes, bits, dts::UhdMix::general, sample_rate_ != 0);
    if (ftoc.required) return incomplete(ftoc.required);
    if (!ftoc.error.empty()) return invalid(ftoc.error);
    DtsUhdDirectory frame;
    frame.sync_frame = ftoc.sync;
    frame.ftoc_bytes = frame.frame_bytes = ftoc.size;
    if (ftoc.sync) {
        if (auto error = sync_fields(bits, frame); !error.empty()) return invalid(error);
        if (sample_rate_ && sample_rate_ != frame.sample_rate)
            return invalid("dts_uhd_sample_rate_change");
    } else {
        frame.clock_rate = clock_rate_;
        frame.frame_duration = frame_duration_;
        frame.sample_rate = sample_rate_;
        frame.interactive_limits = interactive_limits_;
        frame.presentations = presentations_;
    }
    if (auto error = read_presentations(bits, frame); !error.empty()) return invalid(error);
    frame.samples = frame.frame_duration * (frame.sample_rate / frame.clock_rate);

    // Table 6-20. Both lists have up to 255 entries of at most 65535 bytes.
    // Finish counting the whole frame even if the supplied prefix ends early.
    const auto payload = [&](unsigned size) -> Bytes {
        const auto offset = frame.frame_bytes;
        frame.frame_bytes += size;
        if (frame.frame_bytes > bytes.size()) return {};
        return bytes.subspan(offset, size);
    };
    const auto md_count = variable(bits, {2, 4, 6, 8});
    if (!md_count) return invalid(short_ftoc);
    if (*md_count > 255) return invalid("invalid_dts_uhd_metadata_count");
    frame.metadata.reserve(*md_count);
    for (unsigned n = 0; n < *md_count; ++n) {
        const auto size = variable(bits, {6, 9, 12, 15});
        std::uint64_t crc;
        if (!size || !bits.read(1, crc)) return invalid(short_ftoc);
        const unsigned trailer = crc ? 2 : 0;
        if (*size <= trailer || *size > 32767) return invalid("invalid_dts_uhd_metadata_size");
        const auto data = payload(*size);
        if (data.empty()) continue;
        if (crc && !dts::valid_crc(data)) return invalid("dts_uhd_metadata_crc");
        frame.metadata.push_back({data.first(*size - trailer), crc != 0});
    }

    const auto ac_count = variable(bits, {2, 4, 6, 8});
    if (!ac_count) return invalid(short_ftoc);
    if (*ac_count > 255) return invalid("invalid_dts_uhd_audio_count");
    frame.audio.reserve(*ac_count);
    decltype(audio_ids_) current{};
    for (unsigned n = 0; n < *ac_count; ++n) {
        const auto index = variable(bits, {2, 4, 6, 8});
        if (!index) return invalid(short_ftoc);
        if (*index > 255 || current[*index]) return invalid("invalid_dts_uhd_audio_index");
        std::uint64_t explicit_id = 1;
        if (!ftoc.sync && !bits.read(1, explicit_id)) return invalid(short_ftoc);
        if (explicit_id) {
            const auto id = variable(bits, {2, 4, 6, 8});
            if (!id) return invalid(short_ftoc);
            if (*id > 255) return invalid("invalid_dts_uhd_audio_id");
            current[*index] = static_cast<std::uint8_t>(*id);
        } else {
            if (!audio_ids_[*index]) return invalid("missing_dts_uhd_audio_id");
            current[*index] = audio_ids_[*index];
        }
        const auto id = *current[*index];
        unsigned size = 0; // A NULL audio chunk has no length field.
        if (id != 0) {
            const auto length = variable(bits, {9, 11, 13, 16});
            if (!length) return invalid(short_ftoc);
            if (*length == 0 || *length > 65535) return invalid("invalid_dts_uhd_audio_size");
            size = *length;
        }
        frame.audio.push_back({*index, id, payload(size)});
    }
    if (ftoc.sync) {
        std::uint64_t smoothing;
        if (!bits.read(1, smoothing)) return invalid(short_ftoc);
        if (smoothing) return invalid("unsupported_dts_uhd_pbr");
    }
    if (bytes.size() < frame.frame_bytes) return incomplete(frame.frame_bytes);

    // Commit presentation updates and audio IDs together after every
    // chunk has arrived and all signalled checksums have passed.
    presentations_ = frame.presentations;
    audio_ids_ = current;
    clock_rate_ = frame.clock_rate;
    frame_duration_ = frame.frame_duration;
    sample_rate_ = frame.sample_rate;
    interactive_limits_ = frame.interactive_limits;
    return {Status::frame_ready, frame.frame_bytes, 0, {}, std::move(frame)};
}

} // namespace ooa
