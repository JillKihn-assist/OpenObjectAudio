// SPDX-License-Identifier: Apache-2.0
#include "hd_layout.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace ooa {
namespace {

using Bytes = std::span<const std::uint8_t>;

bool possible_exss(Bytes bytes) noexcept {
    constexpr std::array<std::uint8_t, 4> sync{0x64, 0x58, 0x20, 0x25};
    const auto prefix = bytes.first(std::min(sync.size(), bytes.size()));
    return std::equal(prefix.begin(), prefix.end(), sync.begin());
}

DtsAccessUnitResult invalid(std::size_t offset, std::string_view reason) noexcept {
    return {DtsProbeStatus::error, 0, 0, offset, reason};
}

} // namespace

DtsAccessUnitResult inspect_dts_access_unit(Bytes bytes, bool at_end) noexcept {
    DtsAccessUnitResult unit;
    unit.status = DtsProbeStatus::frame_ready;
    if (bytes.size() < 4 || !possible_exss(bytes)) {
        const auto first = probe_dts_frame(bytes, at_end);
        if (first.status != DtsProbeStatus::frame_ready)
            return {first.status, 0, first.required_bytes, 0, first.error};
        unit.core = first.frame;
        unit.consumed_bytes = first.consumed_bytes;
        auto tail = bytes.subspan(first.consumed_bytes);
        if (tail.empty() && at_end) return unit;
        const auto padding = (4 - first.consumed_bytes % 4) % 4;
        if (padding && !tail.empty() && tail.front() == 0) {
            if (tail.size() < padding)
                return at_end ? invalid(first.consumed_bytes, "truncated_dts_alignment")
                              : DtsAccessUnitResult{DtsProbeStatus::need_more, 0, first.consumed_bytes + padding};
            if (!std::ranges::all_of(tail.first(padding), [](auto b) { return b == 0; }))
                return invalid(first.consumed_bytes, "invalid_dts_alignment");
            tail = tail.subspan(padding);
        } else if (!possible_exss(tail)) {
            return unit;
        } else if (tail.empty()) {
            return {DtsProbeStatus::need_more, 0, first.consumed_bytes + 1};
        } else if (padding) {
            return invalid(first.consumed_bytes, "unaligned_dts_exss");
        }
        if (first.frame.packing != DtsPacking::be16)
            return invalid(first.consumed_bytes, "unsupported_dts_hd_packing");
        unit.exss_offset = first.consumed_bytes + padding;
    }

    const auto extension = parse_dts_hd(bytes.subspan(unit.exss_offset));
    if (extension.status == DtsHdStatus::need_input) {
        if (at_end) return invalid(unit.exss_offset, "truncated_dts_exss");
        return {DtsProbeStatus::need_more, 0, unit.exss_offset + extension.required_bytes};
    }
    if (extension.status == DtsHdStatus::error) return invalid(unit.exss_offset, extension.error);
    unit.hd = extension.frame;
    if (unit.hd.index) return invalid(unit.exss_offset, "expected_dts_exss_zero");
    const auto& asset = unit.hd.assets[0];
    const auto& component = asset.components[0];
    const auto& presentation = unit.hd.presentations[0];
    // Table E-2, constructions 19..21. A multi-asset directory requires
    // presentation selection. Never substitute its first Core by position.
    if (!unit.has_core() && unit.hd.asset_count == 1 && unit.hd.presentation_count == 1 &&
        asset.index == 0 && (!unit.hd.static_fields || presentation.asset_masks[0] == 1) &&
        component.kind == DtsHdComponentKind::core && component.sync_present) {
        if (asset.component_mask & 0x00f) return invalid(component.byte_offset, "conflicting_dts_core_location");
        const auto data = bytes.subspan(component.byte_offset, component.byte_count);
        if (const auto error = dts::read_embedded_core(data, unit.core); !error.empty())
            return invalid(component.byte_offset, error);
    }
    if (unit.has_core() && unit.hd.static_fields &&
        unit.core.samples * unit.hd.reference_clock != unit.hd.duration_samples * unit.core.sample_rate)
        return invalid(unit.exss_offset, "dts_substream_duration_mismatch");
    unit.consumed_bytes = unit.exss_offset + unit.hd.byte_count;

    // ExSS 1..3 extend the same AU. Do not deliver only its first asset.
    const auto tail = bytes.subspan(unit.consumed_bytes);
    if (possible_exss(tail)) {
        if (tail.size() < 6 && !at_end)
            return {DtsProbeStatus::need_more, 0, unit.consumed_bytes + 6};
        if (tail.size() >= 6 && (tail[5] >> 6))
            return invalid(unit.consumed_bytes, "unsupported_multiple_dts_exss");
    }
    return unit;
}

namespace dts {
std::string_view select_lbr_asset(const DtsHdFrame& hd, std::optional<unsigned> presentation,
                                  const DtsHdAsset*& selected) noexcept {
    selected = nullptr;
    if (!presentation && (hd.presentation_count != 1 || hd.asset_count != 1))
        return "DTS Express requires an explicit presentation";
    const auto index = presentation.value_or(0);
    if (index >= hd.presentation_count) return "DTS Express presentation unavailable";
    // TS 102 114 Table 7-2 addresses assets by ID, independently of the
    // order of descriptors and payloads in each access unit.
    const auto mask = hd.static_fields ? hd.presentations[index].asset_masks[0] : 1u;
    if (!std::has_single_bit(mask)) return "expected one active DTS Express asset";
    const auto id = static_cast<unsigned>(std::countr_zero(mask));
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    const auto asset = std::ranges::find(assets, id, &DtsHdAsset::index);
    if (id >= hd.asset_count || asset == assets.end() ||
        asset->component_mask != static_cast<unsigned>(DtsHdComponentKind::lbr))
        return "expected an independent LBR asset";
    selected = &*asset;
    return {};
}

// DTS-HD static fields can be omitted on subsequent packets of the same stream.
std::string_view HdLayout::configure(const DtsHdFrame& frame, const DtsHdAsset& asset) noexcept {
    if (frame.static_fields) {
        if (!asset.one_to_one) return "DTS-HD asset does not declare speaker feeds";
        *this = {frame.reference_clock, frame.duration_samples, asset.channels, asset.channel_mask,
                 asset.sample_rate, asset.pcm_bits};
    } else if (!clock) {
        return "missing initial DTS-HD static fields";
    }
    return {};
}

std::string_view configure_hd(const DtsAccessUnitResult& unit, HdLayout& hd) noexcept {
    if (unit.core.termination) return "unsupported DTS termination frame";
    if (unit.core.encoder_version > 7) return "unsupported DTS encoder revision";
    if (unit.core.audio_mode == 1) return "DTS dual mono needs programme selection";
    if (!unit.has_hd()) {
        hd = {};
        return {};
    }
    const auto& frame = unit.hd;
    if (frame.asset_count != 1 || frame.presentation_count != 1)
        return "expected one DTS-HD presentation and one asset in ExSS 0";
    const auto& asset = frame.assets[0];
    if (asset.index != 0 || (frame.static_fields && frame.presentations[0].asset_masks[0] != 1))
        return "expected active DTS-HD asset 0";
    if (const auto error = hd.configure(frame, asset); !error.empty()) return error;
    if (((asset.component_mask & 0x010) && !unit.core.in_exss) || asset.coding_mode == 3)
        return "unsupported DTS-HD embedded Core or auxiliary asset";
    if ((asset.component_mask & 0x001) && !unit.has_core())
        return "DTS-HD asset requires a Core substream";
    return {};
}

} // namespace dts
} // namespace ooa
