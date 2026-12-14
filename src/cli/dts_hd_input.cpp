// SPDX-License-Identifier: Apache-2.0
#include "dts_hd_input.hpp"
#include "media.hpp"
#ifdef OOA_CLI_DTS
#include <ooa/dts_access_unit.hpp>
#endif

namespace cli {
namespace {
constexpr unsigned samples_per_au = 512;

size_t unit_size(std::span<const uint8_t> bytes, int64_t position, size_t offset) {
#ifdef OOA_CLI_DTS
    const auto unit = ooa::inspect_dts_access_unit(bytes, true);
    if (unit.status != ooa::DtsProbeStatus::frame_ready)
        throw std::runtime_error("invalid DTS-HD AU at packet position " + std::to_string(position) +
                                 ", offset " + std::to_string(offset + unit.byte_offset) +
                                 ": " + std::string(unit.error));
    return unit.consumed_bytes;
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

int64_t packet_samples(const AVPacket &packet, int rate) {
    if (rate != 48000) throw std::runtime_error("DTS-HD object tracks require 48 kHz");
    std::span<const uint8_t> bytes(packet.data, packet.size);
    int64_t count = 0;
    while (!bytes.empty()) {
        const auto n = unit_size(bytes, packet.pos, packet.size - bytes.size());
        bytes = bytes.subspan(n);
        count += samples_per_au;
    }
    return count;
}

bool dts(const AVCodecParameters &codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO && codec.codec_id == AV_CODEC_ID_DTS;
}
} // namespace

DtsHdInput::DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream)
    : input_(path, stream, {"DTS-HD", dts, packet_samples, true}, samples_per_au) {}

std::span<const uint8_t> DtsHdInput::next() {
    if (remaining_.empty()) {
        elementary_ += packet_.size();
        packet_ = remaining_ = input_.next();
        if (packet_.empty()) return {};
        ++packets_;
    }
    offset_ = packet_.size() - remaining_.size();
    const auto n = input_.packet_samples() == samples_per_au ? remaining_.size() :
                   unit_size(remaining_, input_.packet_position(), offset_);
    const auto unit = remaining_.first(n);
    remaining_ = remaining_.subspan(n);
    windows_.clear();
    for (auto left = samples_per_au; left;) {
        const auto slice = input_.take(left);
        if (slice.keep) windows_.push_back({samples_, samples_ + slice.frames});
        left -= slice.frames;
        samples_ += slice.frames;
    }
    return unit;
}

// The first successfully decoded AU has a single asset with static fields.
// A MOV ddts channel mask may lose channels in the demuxer.
unsigned DtsHdInput::compatibility_channels() const {
#ifdef OOA_CLI_DTS
    return ooa::inspect_dts_access_unit(packet_, true).hd.assets[0].channels;
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

uint64_t DtsHdInput::source_offset() const {
    if (input_.matroska()) return elementary_ + offset_;
    if (input_.packet_position() < 0) throw std::runtime_error("missing MP4 sample position");
    return static_cast<uint64_t>(input_.packet_position()) + offset_;
}
} // namespace cli
