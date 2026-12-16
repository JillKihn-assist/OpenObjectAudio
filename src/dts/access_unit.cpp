// SPDX-License-Identifier: Apache-2.0
#include "hd_layout.hpp"
#include "speaker_masks.hpp"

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

DtsAccessUnitResult inspect_au(Bytes bytes, bool at_end, decltype(&parse_dts_hd) parse) noexcept {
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

    const auto extension = parse(bytes.subspan(unit.exss_offset));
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
        component.kind == DtsHdComponentKind::core) {
        if (asset.component_mask & 0x00f) return invalid(component.byte_offset, "conflicting_dts_core_location");
        if (component.sync_distance == 1) {
            const auto data = bytes.subspan(component.byte_offset, component.byte_count);
            if (const auto error = dts::read_embedded_core(data, unit.core); !error.empty())
                return invalid(component.byte_offset, error);
        }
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

} // namespace

DtsAccessUnitResult inspect_dts_access_unit(Bytes bytes, bool at_end) noexcept {
    return inspect_au(bytes, at_end, parse_dts_hd);
}

namespace dts {
DtsAccessUnitResult inspect_programmes(Bytes bytes, bool at_end) noexcept {
    return inspect_au(bytes, at_end, parse_exss_directory);
}

std::string_view ExssSelection::apply(DtsAccessUnitResult& unit, Bytes au) noexcept {
    auto& hd = unit.hd;
    if (!presentation) {
        if (hd.requires_presentation())
            return "unsupported_dts_exss_selection_required";
        // A sole embedded Core still needs an active asset declaration,
        // including on AUs that carry only a fragment of the selected frame.
        if (unit.asset().components[0].kind != DtsHdComponentKind::core) return {};
    }
    const auto index = presentation.value_or(0);
    if (index >= hd.presentation_count) return "unsupported_dts_exss_presentation";
    // TS 102 114 Table 7-2. Each set bit names an asset ID. Two or
    // more active assets require mixing or replacement instructions.
    const auto mask = hd.static_fields ? hd.presentations[index].asset_masks[0] : 1u;
    if (!std::has_single_bit(mask)) return "unsupported_dts_exss_active_assets";
    const auto id = static_cast<unsigned>(std::countr_zero(mask));
    if (asset_id && *asset_id != id) return "unsupported_dts_exss_asset_change";
    if (const auto error = select_asset(unit, au, id); !error.empty()) return error;
    if (presentation) asset_id = id;
    return {};
}

std::string_view ExssSelection::select_asset(DtsAccessUnitResult& unit, Bytes au, unsigned id) noexcept {
    auto& hd = unit.hd;
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    const auto it = std::ranges::find(assets, id, &DtsHdAsset::index);
    // 7.5.3.2: a Core-only primary can precede an ExSS carrying only
    // supplemental assets. Its channel arrangement comes from the Core.
    if (!id && it == assets.end() && hd.mix_count && unit.has_core() && unit.exss_offset) {
        hd = {};
        return {};
    }
    if (it == assets.end()) return "unsupported_dts_exss_external_asset";

    if (hd.multiple_assets()) {
        const auto error = inspect_components(*it, au.subspan(unit.exss_offset));
        if (!error.empty()) return error;
    }
    const auto& component = it->components[0];
    if (component.kind == DtsHdComponentKind::core) {
        if (it->component_mask & 0xf) return "invalid_dts_exss_core_location";
        if (component.sync_distance != 1) {
            // The reader reassembles this asset. Its reference can never
            // come from the separate Core of another presentation.
            unit.core = {};
        } else if (!unit.core.in_exss) {
            const auto bytes = au.subspan(unit.exss_offset + component.byte_offset, component.byte_count);
            DtsFrame frame;
            if (const auto error = read_embedded_core(bytes, frame); !error.empty()) return error;
            if (hd.static_fields && frame.samples * hd.reference_clock != hd.duration_samples * frame.sample_rate)
                return "invalid_dts_exss_core_duration";
            unit.core = frame;
        }
    } else if (it->component_mask & 1) {
        if (!unit.has_core() || id != 0) return "unsupported_dts_exss_missing_core";
    } else {
        // An independent asset does not inherit another programme's Core.
        unit.core = {};
    }
    unit.asset_slot = static_cast<unsigned>(it - assets.begin());
    return {};
}

bool mix_requires_preroll(const DtsAccessUnitResult& part) noexcept {
    if (!part.has_core()) return false;
    const auto& asset = part.asset();
    if (part.core.sample_rate != asset.sample_rate) return true;
    const auto roles = asset.component_mask & 0x008 ? std::span<const SpeakerRole>(es_order)
                                                    : core_primary_order(part.core.audio_mode);
    return !roles.empty() && !matches_core(asset.channels, asset.channel_mask, roles, part.core.lfe != 0);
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
    const auto& asset = unit.asset();
    if (!unit.asset_slot) {
        if (frame.asset_count != 1 || frame.presentation_count != 1)
            return "expected one DTS-HD presentation and one asset in ExSS 0";
        if (asset.index != 0 || (frame.static_fields && frame.presentations[0].asset_masks[0] != 1))
            return "expected active DTS-HD asset 0";
    }
    if (const auto error = hd.configure(frame, asset); !error.empty()) return error;
    if (((asset.component_mask & 0x010) && !unit.core.in_exss) || asset.coding_mode == 3)
        return "unsupported DTS-HD embedded Core or auxiliary asset";
    if ((asset.component_mask & 0x001) && !unit.has_core())
        return "DTS-HD asset requires a Core substream";
    return {};
}

} // namespace dts
} // namespace ooa
