// SPDX-License-Identifier: Apache-2.0
#include "fd.hpp"

#include <algorithm>

namespace ooa::mpegh {

std::string_view FdDecoder::set_config(Bytes bytes, const MpeghConfig& c) {
    if (!config_.empty())
        return std::ranges::equal(bytes, config_) ? "" : "unsupported MPEG-H configuration change";

    // The frame reader below starts at the CPE after a possible AudioPreRoll.
    // Check the element type, not just the number of declared signals.
    if (c.profile_level < 11 || c.profile_level > 14 || c.sample_rate != 48000 ||
        c.frame_length_index != 1 || c.receiver_delay_compensation)
        return "unsupported MPEG-H frame profile";
    if (c.reference_layout.cicp != 2 || c.groups.size() != 1 || c.groups.front().type != 0 ||
        (c.groups.front().layout && c.groups.front().layout->cicp != 2))
        return "unsupported MPEG-H speaker layout";
    if (!c.plain_channel_pair || c.element_lengths || !c.config_extensions.empty() ||
        c.element_extensions.size() > 1 || (!c.element_extensions.empty() && c.element_extensions.front() != 3))
        return "unsupported MPEG-H elements or coding tools";
    const auto pad = bytes.size() * 8 - c.syntax_bits;
    if (bytes.back() & ((1u << pad) - 1)) return "invalid MPEG-H configuration padding";
    config_.assign(bytes.begin(), bytes.end());
    return {};
}

std::string_view FdDecoder::configure(Bytes bytes) {
    auto event = inspect_mpegh_config(bytes);
    if (!event.error.empty()) return event.error;
    if (const auto err = set_config(bytes, *event.config); !err.empty()) return err;
    raw_ = std::move(event.config);
    return {};
}

FdResult FdDecoder::decode(Bytes bytes) {
    return frame(bytes, inspect_mpegh_frame(bytes, *raw_));
}

FdResult FdDecoder::push(const MhasPacket& packet, std::uint64_t offset) {
    return accept(packet, stream_.push(packet, offset));
}

FdResult FdDecoder::accept(const MhasPacket& packet, const MpeghEvent& event) {
    if (!event.error.empty()) return {event.error};
    // ISO/IEC 23008-3 Table 226: application packet types have their own
    // label space and cannot change the decoder's programme state.
    if ((packet.type >= 128 && packet.type <= 261) || packet.type >= 390) return {};
    if (packet.label > 16) return {"unsupported MPEG-H auxiliary stream"};
    switch (packet.type) {
    case 0: case 6: case 7: case 14: case 17: // Fill, sync, sync gap, buffer info and truncation.
        return {};
    case 1:
        if (label_ && label_ != packet.label) return {"unsupported MPEG-H main stream change"};
        label_ = packet.label;
        return {set_config(packet.payload, *event.config)};
    case 2:
        return frame(packet.payload, event);
    default:
        return {"unsupported MHAS packet in MPEG-H FD stream"};
    }
}

FdResult FdDecoder::frame(Bytes bytes, const MpeghEvent& event) {
    if (!event.error.empty()) return {event.error};
    // The independent entry initializes both spectral contexts. A repeated
    // configuration alone neither primes the decoder nor clears its overlap.
    if (!event.independent && (!started_ || event.preroll))
        return {"unsupported dependent MPEG-H entry point"};
    if (event.preroll) {
        const auto& pre = *event.preroll;
        if (pre.apply_crossfade || pre.frames.size() != 1)
            return {"unsupported MPEG-H AudioPreRoll sequence"};
        // The inspector bounded the config and inner AU within the declared
        // extension. These byte-sized payloads can start at any bit offset.
        if (pre.config_bytes) {
            if (pre.config_bytes != config_.size()) return {"unsupported MPEG-H preroll configuration change"};
            BitReader config(bytes);
            (void)config.skip(pre.config_bit_offset);
            for (const auto b : config_) {
                std::uint64_t value;
                if (!config.read(8, value) || b != value)
                    return {"unsupported MPEG-H preroll configuration change"};
            }
        }
        // At a random access point the embedded AU supplies the preceding
        // overlap. During uninterrupted playback that history is already
        // live. Keep the marker in the block for MP4 sync validation.
        if (!started_) {
            const auto& au = pre.frames.front();
            auto prior = *BitReader::from_range({bytes, au.bit_offset, au.bytes * 8});
            (void)prior.skip(2); // independent, without nested preroll
            if (auto err = pair_.decode(prior, samples_); !err.empty()) return {err};
        }
    }
    BitReader current(bytes);
    (void)current.skip(event.audio_bit_offset);
    if (auto err = pair_.decode(current, samples_, event.independent); !err.empty()) return {err};
    started_ = true;
    const auto& t = *event.timing;
    return {{}, true, event.independent, std::span(samples_).subspan(t.first_sample * 2, t.samples * 2),
            unsigned(event.preroll.has_value()), t.first_sample, t.frame_samples - t.first_sample - t.samples};
}

std::string_view FdDecoder::finish() const noexcept {
    return stream_.finish();
}

void FdDecoder::reset() noexcept {
    stream_ = {};
    if (!raw_) config_.clear();
    label_ = 0;
    started_ = false;
    pair_.reset();
}

} // namespace ooa::mpegh
