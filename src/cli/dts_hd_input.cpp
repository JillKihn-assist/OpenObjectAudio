// SPDX-License-Identifier: Apache-2.0
#include "dts_hd_input.hpp"
#include "media.hpp"
#ifdef OOA_CLI_DTS
#include "dts_raw.hpp"
#include "../dts/hd_layout.hpp"
#include "../dts/hd_objects.hpp"
#include "../dts/height.hpp"
#include "../dts/speaker_masks.hpp"
#include "../dts/xll_bed.hpp"
#include <algorithm>
#endif

namespace cli {
namespace {
#ifdef OOA_CLI_DTS
DtsHdKind xll_kind(const ooa::DtsXllFrame &frame) {
    if (ooa::dts::hd_object_prefix(frame)) return DtsHdKind::objects;
    if (ooa::dts::height_prefix(frame)) return DtsHdKind::fixed_heights;
    return DtsHdKind::ma;
}
#endif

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
    const auto dts_groups = [&] {
        return asset.channel_mask ? asset.channel_mask
            : ooa::dts::xll_speaker_groups(ooa::dts::immediate_xll_mask(asset));
    };
    if (!unit.has_core() && assets.size() == 1 && unit.hd.presentation_count == 1 &&
        asset.component_mask == static_cast<unsigned>(xll)) {
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = DtsHdKind::xll, .channel_mask = dts_groups()};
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
    const auto &base = unit.core;
    const bool embedded = base.extension_present && base.extension_id == 6;
    if (base.in_exss && asset.component_mask == static_cast<unsigned>(core)) {
        return {.bytes = unit.consumed_bytes, .rate = base.sample_rate, .frames = base.samples,
                .channels = asset.channels, .kind = base.audio_mode == 1 ? DtsHdKind::dual_mono : DtsHdKind::core,
                .channel_mask = asset.channel_mask, .core_rate = base.sample_rate, .core_frames = base.samples,
                .construction = 19};
    }
    if (unit.has_core() && !unit.has_hd()) {
        auto kind = DtsHdKind::core;
        if (base.audio_mode == 1) kind = DtsHdKind::dual_mono;
        else if (embedded) kind = DtsHdKind::hra;
        else if (base.extension_present && base.extension_id == 0) kind = DtsHdKind::es;
        else if (base.extension_present && base.extension_id == 2) kind = DtsHdKind::x96;
        const unsigned factor = kind == DtsHdKind::x96 ? 2 : 1;
        const auto count = base.samples + base.padding_samples();
        return {.bytes = unit.consumed_bytes, .rate = factor * base.sample_rate,
                .frames = factor * count, .channels = 0, .kind = kind, .core_clock = true,
                .core_rate = base.sample_rate, .core_frames = count};
    }
    if (unit.has_core() && has(xll)) {
        // Table E-2. The timing of the compatible Core and the lossless
        // asset is identical, but their PCM rates can differ by 2x or 4x.
        const auto construction = base.in_exss ? 21u : !base.extension_present ? 14u :
                                  base.extension_id == 0 ? 15u : 16u;
        const bool pending = asset.xll_delay_frames || !asset.xll.navi_bytes;
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = pending ? DtsHdKind::pending_xll : xll_kind(asset.xll),
                .buffered_xll = pending || asset.xll_buffer_bytes != 0, .channel_mask = dts_groups(),
                .core_rate = base.sample_rate, .core_frames = base.samples, .construction = construction};
    }
    const bool hra = unit.has_core() && !has(xll) && (embedded || has(xxch) || has(x96) || has(xbr));
    if (!hra) throw std::runtime_error("unsupported DTS-HD presentation");
    const unsigned factor = has(x96) ? 2 : 1;
    return {.bytes = unit.consumed_bytes, .rate = factor * base.sample_rate,
            .frames = factor * base.samples, .channels = asset.channels, .kind = DtsHdKind::hra,
            .channel_mask = asset.channel_mask, .core_rate = base.sample_rate, .core_frames = base.samples,
            .construction = base.in_exss && has(xxch) ? 20u : 0u};
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

int64_t packet_samples(const AVPacket &packet, int rate, unsigned frames_per_au) {
    std::span<const uint8_t> bytes(packet.data, packet.size);
    int64_t count = 0;
    while (!bytes.empty()) {
        const auto unit = inspect(bytes, packet.pos, packet.size - bytes.size());
        count += unit.samples_at(static_cast<unsigned>(rate), frames_per_au);
        bytes = bytes.subspan(unit.bytes);
    }
    return count;
}

bool dts(const AVCodecParameters &codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO && codec.codec_id == AV_CODEC_ID_DTS;
}
} // namespace

unsigned DtsHdUnit::samples_at(unsigned hz, unsigned nominal) const {
    if (core_clock && core_rate == hz) return core_frames;
    const bool compatible = hz == core_rate || (construction == 16 && hz == 2 * core_rate);
    if (rate && assets <= 1 && rate != hz && !compatible)
        throw std::runtime_error("DTS-HD access unit disagrees with the track sample rate");
    if (core_clock) return frames;
    // Inherited ExSS fields use the initial clock. A multi-asset packet
    // can store an unselected programme first, at another sample rate.
    if (uint64_t{frames} * hz != uint64_t{nominal} * rate ||
        (core_rate && uint64_t{core_frames} * hz != uint64_t{nominal} * core_rate))
        throw std::runtime_error("DTS-HD access unit duration changed within the track");
    return nominal;
}

DtsHdUnit dts_hd_unit(std::span<const uint8_t> bytes, std::optional<unsigned> presentation) {
    return inspect(bytes, 0, 0, presentation);
}

DtsXllStart first_xll_presentation(const std::filesystem::path &path, std::optional<unsigned> stream) {
#ifdef OOA_CLI_DTS
    std::optional<DtsHdInput> probe;
    std::ifstream file;
    DtsRawInput raw(file);
    if (stream) probe.emplace(path, stream);
    else file.open(path, std::ios::binary);
    DtsXllStart start;
    ooa::dts::XllBedDecoder decoder;
    try {
        for (;;) {
            const auto bytes = probe ? probe->next() : raw.next().unit;
            if (bytes.empty()) throw std::runtime_error("DTS track ended before the first lossless XLL frame");
            auto unit = ooa::inspect_dts_access_unit(bytes, true);
            if (!unit.has_core()) throw std::runtime_error("expected a Core-backed XLL presentation");
            auto exss = bytes.subspan(unit.exss_offset);
            if (const auto error = decoder.select(unit, exss); !error.empty())
                throw std::runtime_error(std::string(error));
            if (!decoder.waiting()) {
                start.kind = xll_kind(unit.hd.assets[0].xll);
                return start;
            }
            const auto &layout = decoder.layout();
            const auto frames = ooa::dts::exss_samples(layout.duration, layout.clock, layout.rate);
            if (!frames || !layout.matches(unit, *frames, layout.rate))
                throw std::runtime_error("DTS-HD preroll duration mismatch");
            start.audible |= !probe || !probe->windows().empty();
            start.samples += *frames;
            start.bytes += bytes.size();
            ++start.units;
        }
    } catch (std::string_view error) {
        throw std::runtime_error(std::string(error));
    }
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

DtsHdInput::DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream,
                       std::optional<unsigned> presentation, std::optional<DtsHdKind> selected)
    : input_(path, stream, {"DTS-HD", dts, packet_samples, true},
             [this, presentation, selected](std::span<const uint8_t> first, int rate) {
                 const auto unit = inspect(first, 0, 0, presentation, rate);
                 if (!unit.rate) throw std::runtime_error("missing initial DTS-HD static fields");
                 const auto track_rate = static_cast<unsigned>(rate);
                 // A standalone Core can advertise its base clock with
                 // embedded X96. ExSS tracks declare the asset clock even
                 // when this reader explicitly selects compatible Core.
                 if (unit.assets <= 1 && unit.rate != track_rate &&
                     !(unit.core_clock && unit.core_rate == track_rate))
                     throw std::runtime_error("DTS-HD access unit disagrees with the track sample rate");
                 variable_clock_ = unit.core_clock;
                 pending_xll_ = unit.kind == DtsHdKind::pending_xll;
                 high_rate_ = unit.rate != unit.core_rate;
                 const auto hz = unit.output_rate(selected.value_or(unit.kind));
                 const auto count = hz == unit.rate ? unit.frames : unit.core_frames * (hz / unit.core_rate);
                 TimedAudioInput::AuClock clock{hz, count};
                 if (unit.construction) {
                     clock.core_output_rate = unit.rate;
                     clock.core_construction = unit.construction;
                     clock.dts_groups = unit.channel_mask;
                 } else if (unit.core_clock && unit.kind != DtsHdKind::hra) {
                     clock.core_output_rate = unit.rate;
                     clock.core_construction = unit.kind == DtsHdKind::x96 ? 4u : unit.kind == DtsHdKind::es ? 2u : 1u;
                 }
                 if (unit.assets > 1) clock.first_asset_rate = unit.first_asset_rate;
                 if (unit.kind == DtsHdKind::xll) clock.dts_groups = unit.channel_mask;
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
    frames_ = input_.frames_per_au();
    auto n = remaining_.size();
    if (variable_clock_ || input_.packet_samples() != frames_) {
        const auto unit = inspect(remaining_, input_.packet_position(), offset_);
        n = unit.bytes;
        frames_ = unit.samples_at(input_.sample_rate(), frames_);
    }
    remaining_ = remaining_.subspan(n);
    windows_.clear();
    for (auto left = frames_; left;) {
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
