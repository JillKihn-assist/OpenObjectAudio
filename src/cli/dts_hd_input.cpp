// SPDX-License-Identifier: Apache-2.0
#include "dts_hd_input.hpp"
#include "media.hpp"
#ifdef OOA_CLI_DTS
#include <ooa/dts_access_unit.hpp>
#endif

namespace cli {
DtsHdUnit dts_hd_unit(std::span<const uint8_t> bytes, int64_t position, size_t offset) {
#ifdef OOA_CLI_DTS
    const auto unit = ooa::inspect_dts_access_unit(bytes, true);
    if (unit.status != ooa::DtsProbeStatus::frame_ready)
        throw std::runtime_error("invalid DTS-HD AU at packet position " + std::to_string(position) +
                                 ", offset " + std::to_string(offset + unit.byte_offset) +
                                 ": " + std::string(unit.error));
    using enum ooa::DtsHdComponentKind;
    const auto &asset = unit.hd.assets[0];
    if (!unit.has_core() && asset.component_mask == static_cast<unsigned>(lbr)) {
        // TS 102 114 F.4.2.3. The ExSS reference clock can differ from
        // the decoded PCM rate, including for the 3/2-duration LBR modes.
        unsigned frames{};
        if (unit.hd.static_fields) {
            const auto ticks = unit.hd.duration_samples * asset.sample_rate;
            if (ticks % unit.hd.reference_clock)
                throw std::runtime_error("DTS Express duration is not an integral number of samples");
            frames = ticks / unit.hd.reference_clock;
        }
        return {unit.consumed_bytes, asset.sample_rate, frames, asset.channels, DtsHdKind::express};
    }
    const auto has = [&](auto component) { return asset.component_mask & static_cast<unsigned>(component); };
    const bool embedded = unit.core.extension_present && unit.core.extension_id == 6;
    const bool hra = unit.has_core() && !has(xll) && (embedded || has(xxch) || has(x96) || has(xbr));
    // HD Objects v1 carries 512 samples at 48 kHz, including standalone XLL.
    if (!hra) return {unit.consumed_bytes, 48000, 512, asset.channels, DtsHdKind::objects,
                      unit.has_core() && has(xll) && asset.xll_buffer_bytes != 0};
    const unsigned factor = has(x96) ? 2 : 1;
    return {unit.consumed_bytes, factor * unit.core.sample_rate, factor * unit.core.samples, asset.channels, DtsHdKind::hra};
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

namespace {
unsigned track_frames(const DtsHdUnit &unit, int rate, unsigned frames_per_au = 0) {
    if (unit.kind == DtsHdKind::express && !unit.rate) {
        if (!frames_per_au) throw std::runtime_error("missing initial DTS Express static fields");
        return frames_per_au;
    }
    if (unit.rate != static_cast<unsigned>(rate))
        throw std::runtime_error("DTS-HD access unit disagrees with the track sample rate");
    if (frames_per_au && unit.frames != frames_per_au)
        throw std::runtime_error("DTS-HD access unit duration changed within the track");
    return unit.frames;
}

int64_t packet_samples(const AVPacket &packet, int rate, unsigned frames_per_au) {
    std::span<const uint8_t> bytes(packet.data, packet.size);
    int64_t count = 0;
    while (!bytes.empty()) {
        const auto unit = dts_hd_unit(bytes, packet.pos, packet.size - bytes.size());
        count += track_frames(unit, rate, frames_per_au);
        bytes = bytes.subspan(unit.bytes);
    }
    return count;
}

bool dts(const AVCodecParameters &codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO && codec.codec_id == AV_CODEC_ID_DTS;
}
} // namespace

DtsHdInput::DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream)
    : input_(path, stream, {"DTS-HD", dts, packet_samples, true},
             [](std::span<const uint8_t> first, int rate) { return track_frames(dts_hd_unit(first), rate); }) {}

std::span<const uint8_t> DtsHdInput::next() {
    if (remaining_.empty()) {
        elementary_ += packet_.size();
        packet_ = remaining_ = input_.next();
        if (packet_.empty()) {
            offset_ = 0;
            return {};
        }
        ++packets_;
    }
    offset_ = packet_.size() - remaining_.size();
    const auto samples_per_au = input_.frames_per_au();
    const auto n = input_.packet_samples() == samples_per_au ? remaining_.size() :
                   dts_hd_unit(remaining_, input_.packet_position(), offset_).bytes;
    remaining_ = remaining_.subspan(n);
    windows_.clear();
    for (auto left = samples_per_au; left;) {
        const auto slice = input_.take(left);
        if (slice.keep) windows_.push_back({samples_, samples_ + slice.frames});
        left -= slice.frames;
        samples_ += slice.frames;
    }
    return current();
}

uint64_t DtsHdInput::source_offset() const {
    if (input_.matroska()) return elementary_ + offset_;
    if (input_.packet_position() < 0) throw std::runtime_error("missing MP4 sample position");
    return static_cast<uint64_t>(input_.packet_position()) + offset_;
}
} // namespace cli
