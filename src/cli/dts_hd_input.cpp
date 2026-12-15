// SPDX-License-Identifier: Apache-2.0
#include "dts_hd_input.hpp"
#include "media.hpp"
#ifdef OOA_CLI_DTS
#include "../dts/hd_layout.hpp"
#include "../dts/speaker_masks.hpp"
#include <algorithm>
#endif

namespace cli {
namespace {
DtsHdUnit inspect(std::span<const uint8_t> bytes, int64_t position, size_t offset,
                  std::optional<unsigned> presentation = {}, int container_rate = 0) {
#ifdef OOA_CLI_DTS
    const auto unit = ooa::inspect_dts_access_unit(bytes, true);
    if (unit.status != ooa::DtsProbeStatus::frame_ready)
        throw std::runtime_error("invalid DTS-HD AU at packet position " + std::to_string(position) +
                                 ", offset " + std::to_string(offset + unit.byte_offset) +
                                 ": " + std::string(unit.error));
    using enum ooa::DtsHdComponentKind;
    const auto &asset = unit.hd.assets[0];
    const auto assets = std::span(unit.hd.assets).first(unit.hd.asset_count);
    const auto frames = [&](unsigned rate) {
        if (!unit.hd.static_fields) return 0u;
        const auto count = ooa::dts::exss_samples(unit.hd.duration_samples, unit.hd.reference_clock, rate);
        if (!count) throw std::runtime_error("DTS-HD duration is not an integral number of samples");
        return *count;
    };
    if (!unit.has_core() && assets.size() == 1 && unit.hd.presentation_count == 1 &&
        asset.component_mask == static_cast<unsigned>(xll)) {
        const unsigned groups = asset.channel_mask ? asset.channel_mask
            : ooa::dts::xll_speaker_groups(ooa::dts::immediate_xll_mask(asset));
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = DtsHdKind::xll, .channel_mask = groups};
    }
    if (!unit.has_core() &&
        std::ranges::find(assets, static_cast<unsigned>(lbr), &ooa::DtsHdAsset::component_mask) != assets.end()) {
        // The transport spans the same time for all assets. Keep the ExSS
        // clock while probing so that a bad unselected asset cannot round
        // or invalidate another presentation's frame count.
        if (unit.hd.asset_count > 1) {
            if (container_rate && std::ranges::find(assets, static_cast<unsigned>(container_rate),
                                                     &ooa::DtsHdAsset::sample_rate) == assets.end())
                throw std::runtime_error("DTS Express track rate does not match any asset");
            if (!presentation)
                return {unit.consumed_bytes, unit.hd.reference_clock, unit.hd.duration_samples, 0, DtsHdKind::express,
                        false, unit.hd.presentation_count, unit.hd.asset_count, asset.sample_rate};
        }
        const auto *selected = &asset;
        if (presentation) {
            const auto error = ooa::dts::select_lbr_asset(unit.hd, presentation, selected);
            if (!error.empty()) throw std::runtime_error(std::string(error));
        }
        return {unit.consumed_bytes, selected->sample_rate, frames(selected->sample_rate), selected->channels, DtsHdKind::express,
                false, unit.hd.presentation_count, unit.hd.asset_count, asset.sample_rate};
    }
    const auto has = [&](auto component) { return asset.component_mask & static_cast<unsigned>(component); };
    const bool embedded = unit.core.extension_present && unit.core.extension_id == 6;
    const bool hra = unit.has_core() && !has(xll) && (embedded || has(xxch) || has(x96) || has(xbr));
    // HD Objects v1 carries 512 samples at 48 kHz.
    if (!hra) return {unit.consumed_bytes, 48000, 512, asset.channels, DtsHdKind::objects,
                      unit.has_core() && has(xll) && asset.xll_buffer_bytes != 0};
    const unsigned factor = has(x96) ? 2 : 1;
    return {unit.consumed_bytes, factor * unit.core.sample_rate, factor * unit.core.samples, asset.channels, DtsHdKind::hra};
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

int64_t packet_samples(const AVPacket &packet, int rate, unsigned frames_per_au) {
    std::span<const uint8_t> bytes(packet.data, packet.size);
    int64_t count = 0;
    while (!bytes.empty()) {
        const auto unit = inspect(bytes, packet.pos, packet.size - bytes.size());
        // The first descriptor can move between AUs. The selected PCM
        // rate stays fixed, and inherited ExSS frames use the initial clock.
        if (unit.rate && unit.assets <= 1 && unit.rate != static_cast<unsigned>(rate))
            throw std::runtime_error("DTS-HD access unit disagrees with the track sample rate");
        if (uint64_t{unit.frames} * rate != uint64_t{frames_per_au} * unit.rate)
            throw std::runtime_error("DTS-HD access unit duration changed within the track");
        count += frames_per_au;
        bytes = bytes.subspan(unit.bytes);
    }
    return count;
}

bool dts(const AVCodecParameters &codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO && codec.codec_id == AV_CODEC_ID_DTS;
}
} // namespace

DtsHdUnit dts_hd_unit(std::span<const uint8_t> bytes, std::optional<unsigned> presentation) {
    return inspect(bytes, 0, 0, presentation);
}

DtsHdInput::DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream,
                       std::optional<unsigned> presentation)
    : input_(path, stream, {"DTS-HD", dts, packet_samples, true},
             [presentation](std::span<const uint8_t> first, int rate) {
                 const auto unit = inspect(first, 0, 0, presentation, rate);
                 if (!unit.rate) throw std::runtime_error("missing initial DTS-HD static fields");
                 if (unit.assets <= 1 && unit.rate != static_cast<unsigned>(rate))
                     throw std::runtime_error("DTS-HD access unit disagrees with the track sample rate");
                 TimedAudioInput::AuClock clock{unit.rate, unit.frames};
                 if (unit.assets > 1) clock.first_asset_rate = unit.first_asset_rate;
                 if (unit.kind == DtsHdKind::xll) clock.xll_groups = unit.channel_mask;
                 return clock;
             }) {}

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
                   inspect(remaining_, input_.packet_position(), offset_).bytes;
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
