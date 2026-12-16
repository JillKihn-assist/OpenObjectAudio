// SPDX-License-Identifier: Apache-2.0
#include "dts_hd_input.hpp"
#include "media.hpp"
#ifdef OOA_CLI_DTS
#include "dts_raw.hpp"
#include "../dts/core_span.hpp"
#include "../dts/hd_layout.hpp"
#include "../dts/hd_objects.hpp"
#include "../dts/height.hpp"
#include "../dts/speaker_masks.hpp"
#include "../dts/xll_bed.hpp"
#include <algorithm>
#include <array>
#include <bit>
#endif

namespace cli {
namespace {
#ifdef OOA_CLI_DTS
DtsHdKind xll_kind(const ooa::DtsXllFrame &frame) {
    if (ooa::dts::hd_object_prefix(frame)) return DtsHdKind::objects;
    if (ooa::dts::height_prefix(frame)) return DtsHdKind::fixed_heights;
    return DtsHdKind::ma;
}

unsigned construction_for(const ooa::DtsHdAsset &asset);

DtsHdUnit classify(const ooa::DtsAccessUnitResult &unit) {
    using enum ooa::DtsHdComponentKind;
    const auto &asset = unit.asset();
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
    if (!unit.has_core() && asset.component_mask == static_cast<unsigned>(xll)) {
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = DtsHdKind::xll, .channel_mask = dts_groups()};
    }
    if (!unit.has_core() && asset.component_mask == static_cast<unsigned>(lbr))
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = DtsHdKind::express};
    const auto has = [&](auto component) { return asset.component_mask & static_cast<unsigned>(component); };
    if (!unit.has_core() && has(core)) {
        // Tables 7-7 and E-2. The directory describes one physical AU.
        // Its component may contain only the four-byte Core sync word.
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = DtsHdKind::pending_core,
                .channel_mask = asset.channel_mask, .construction = construction_for(asset)};
    }
    const auto &base = unit.core;
    const bool embedded = base.extension_present && base.extension_id == 6;
    if (base.in_exss && asset.component_mask == static_cast<unsigned>(core)) {
        return {.bytes = unit.consumed_bytes, .rate = base.sample_rate, .frames = base.samples,
                .channels = asset.channels, .kind = base.audio_mode == 1 ? DtsHdKind::dual_mono : DtsHdKind::core,
                .channel_mask = asset.channel_mask, .core_rate = base.sample_rate, .core_frames = base.samples,
                .construction = 19};
    }
    // A primary asset may describe its separate Core in ExSS without
    // carrying any of its coded components in the extension payload.
    const bool separate_only = (asset.component_mask & 1u) && !(asset.component_mask & ~0x0fu);
    if (unit.has_core() && (!unit.has_hd() || separate_only)) {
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
}

// Table E-2. A multi-asset dtsh sample entry describes the first
// physical asset, independently of the selected presentation.
unsigned construction_for(const ooa::DtsHdAsset &asset) {
    // Table 7-15 component masks in E-2 order. Zero denotes an unlisted combination.
    constexpr std::array masks{
        0x001u, 0x009u, 0x003u, 0x005u, // 1..4, Core substream only
        0x041u, 0x021u, 0x029u, 0x023u, 0x061u, // 5..9, XXCH / XBR
        0x081u, 0x089u, 0x083u, 0x0c1u, // 10..13, X96 in ExSS
        0x201u, 0x209u, 0x205u, 0x200u, 0x100u, // 14..18, XLL / LBR
        0x010u, 0x050u, 0x210u // 19..21, Core in ExSS
    };
    const auto match = std::ranges::find(masks, asset.component_mask);
    return match == masks.end() ? 0 : static_cast<unsigned>(match - masks.begin()) + 1;
}

// A directory can reorder descriptors at every AU. Bind each selected
// XLL asset against the original Core and keep its logical ID.
void mixed_xll(const ooa::DtsAccessUnitResult &unit, std::span<const uint8_t> bytes, unsigned mask,
               auto visit) {
    for (const auto &asset : std::span(unit.hd.assets).first(unit.hd.asset_count)) {
        if (!(mask & (1u << asset.index)) ||
            !(asset.component_mask & static_cast<unsigned>(ooa::DtsHdComponentKind::xll))) continue;
        auto part = unit;
        if (const auto error = ooa::dts::ExssSelection::select_asset(part, bytes, asset.index); !error.empty())
            throw std::runtime_error(std::string(error));
        visit(part);
    }
}
#endif

DtsHdUnit inspect(std::span<const uint8_t> bytes, int64_t position, size_t offset,
                  std::optional<unsigned> presentation = {}, int container_rate = 0) {
#ifdef OOA_CLI_DTS
    auto unit = ooa::dts::inspect_programmes(bytes, true);
    if (unit.status != ooa::DtsProbeStatus::frame_ready)
        throw std::runtime_error("invalid DTS-HD AU at packet position " + std::to_string(position) +
                                 ", offset " + std::to_string(offset + unit.byte_offset) +
                                 ": " + std::string(unit.error));
    const auto &hd = unit.hd;
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    const auto presentations = hd.presentation_count;
    const bool directory = hd.requires_presentation();
    // Selecting a Core-only primary removes the supplemental descriptors
    // from the decoding view. Resolve the container description first.
    std::optional<DtsSampleEntry> entry;
    if (directory) {
        if (unit.exss_offset && hd.has_external_primary()) {
            const auto &core = unit.core;
            const auto code = !core.extension_present ? 1u : core.extension_id == 0 ? 2u :
                              core.extension_id == 6 ? 3u : core.extension_id == 2 ? 4u : 0u;
            entry = DtsSampleEntry{core.sample_rate * (code == 4 ? 2u : 1u), code, 0, true};
        } else {
            const auto &first = assets.front();
            entry = DtsSampleEntry{first.sample_rate, construction_for(first), first.channel_mask, hd.multiple_assets()};
        }
        const auto rate = static_cast<unsigned>(container_rate);
        if (rate && rate != entry->rate && std::ranges::find(assets, rate, &ooa::DtsHdAsset::sample_rate) == assets.end())
            throw std::runtime_error("DTS-HD track rate does not match any asset");
    }

    // Unselected packets use the shared reference clock. Decoding a
    // different programme must not depend on another asset's PCM clock.
    DtsHdUnit result{};
    if (directory && !presentation) {
        result = {unit.consumed_bytes, hd.reference_clock, hd.duration_samples, 0, DtsHdKind::directory};
    } else {
        // A mix follows the lowest active ID, independently of the first
        // physical asset used for ddts. The reader validates all contributions.
        const auto mask = presentation && *presentation < hd.presentation_count
                              ? hd.presentations[*presentation].asset_masks[0] : 0u;
        const bool mix = std::popcount(mask) > 1;
        bool pending{}, preroll{};
        if (mix) mixed_xll(unit, bytes, mask, [&](const auto &part) {
            const auto &asset = part.asset();
            if (asset.xll_delay_frames || !asset.xll.navi_bytes) {
                pending = true;
                preroll |= ooa::dts::mix_requires_preroll(part);
            }
        });
        const auto error = mix ? ooa::dts::ExssSelection::select_asset(unit, bytes, std::countr_zero(mask))
                               : ooa::dts::ExssSelection{presentation}.apply(unit, bytes);
        if (!error.empty()) throw std::runtime_error(std::string(error));
        result = classify(unit);
        if (mix) {
            result.kind = DtsHdKind::mix;
            result.buffered_xll = pending;
            result.mix_preroll = preroll;
        }
        result.asset_index = unit.asset().index;
        result.asset_mask = mask;
    }
    result.presentations = presentations;
    result.directory_entry = entry;
    return result;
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
    const bool compatible = hz == core_rate || (construction == 16 && hz == 2 * core_rate) ||
                            needs_core_clock(DtsHdKind::core);
    if (rate && kind != DtsHdKind::directory && rate != hz && !compatible)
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

DtsCoreFormat first_core_format(const std::filesystem::path &path, std::optional<unsigned> stream,
                                std::optional<unsigned> presentation) {
#ifdef OOA_CLI_DTS
    // The main cursor validates the edits and fragment index once its
    // output clock is known. Here only the first coding window is needed.
    std::optional<InputFile> probe;
    Packet packet;
    std::ifstream file;
    DtsRawInput raw(file);
    if (!stream) file.open(path, std::ios::binary);
    if (stream || TimedAudioInput::recognizes(file)) {
        probe.emplace(path, stream, PacketCodec{"DTS-HD", dts, nullptr, true});
        packet = make_packet();
    }
    std::span<const uint8_t> bytes;
    ooa::dts::CoreSpan span;
    ooa::dts::ExssSelection selection{presentation};
    for (;;) {
        if (!probe) bytes = raw.next().unit;
        else if (bytes.empty() && probe->read_demuxed(packet.get()))
            bytes = {packet->data, static_cast<size_t>(packet->size)};
        if (bytes.empty()) throw std::runtime_error("DTS track ended before the first complete Core frame");
        auto unit = ooa::dts::inspect_programmes(bytes, true);
        if (unit.status != ooa::DtsProbeStatus::frame_ready) throw std::runtime_error(std::string(unit.error));
        const auto au = bytes.first(unit.consumed_bytes);
        if (const auto error = selection.apply(unit, au); !error.empty())
            throw std::runtime_error(std::string(error));
        if (const auto error = span.push(unit, au); !error.empty())
            throw std::runtime_error(std::string(error));
        if (unit.has_core())
            return {unit.core.sample_rate, unit.core.audio_mode == 1 ? DtsHdKind::dual_mono : DtsHdKind::core};
        bytes = bytes.subspan(unit.consumed_bytes);
    }
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

DtsXllStart first_xll_presentation(const std::filesystem::path &path, std::optional<unsigned> stream,
                                   std::optional<unsigned> presentation, DtsHdKind kind) {
#ifdef OOA_CLI_DTS
    std::optional<DtsHdInput> probe;
    std::ifstream file;
    DtsRawInput raw(file);
    if (stream) probe.emplace(path, stream, presentation);
    else file.open(path, std::ios::binary);
    DtsXllStart start;
    std::array<ooa::dts::XllBedDecoder, 8> decoders;
    ooa::dts::ExssSelection selection{presentation};
    try {
        for (;;) {
            const auto bytes = probe ? probe->next() : raw.next().unit;
            if (bytes.empty()) throw std::runtime_error("DTS track ended before the first lossless XLL frame");
            auto unit = ooa::dts::inspect_programmes(bytes, true);
            if (unit.status != ooa::DtsProbeStatus::frame_ready) throw std::runtime_error(std::string(unit.error));
            bool waiting{};
            std::optional<unsigned> frames;
            const auto acquire = [&](ooa::DtsAccessUnitResult &part) {
                auto &decoder = decoders[part.asset().index];
                auto exss = bytes.subspan(part.exss_offset);
                if (const auto error = decoder.select(part, exss); !error.empty())
                    throw std::runtime_error(std::string(error));
                const auto &layout = decoder.layout();
                const auto count = ooa::dts::exss_samples(layout.duration, layout.clock, layout.rate);
                if (!count || !layout.matches(part, *count, layout.rate) || (frames && *frames != *count))
                    throw std::runtime_error("DTS-HD preroll duration mismatch");
                frames = count;
                waiting |= decoder.waiting();
            };
            if (kind == DtsHdKind::mix) {
                // Advance every buffer, including assets that are already
                // producing frames while another is still accumulating data.
                if (!presentation || *presentation >= unit.hd.presentation_count)
                    throw std::runtime_error("unsupported_dts_exss_presentation");
                const auto mask = unit.hd.presentations[*presentation].asset_masks[0];
                if (std::popcount(mask) < 2)
                    throw std::runtime_error("--dts-native-mix requires a multi-asset programme");
                mixed_xll(unit, bytes, mask, acquire);
                if (!frames) throw std::runtime_error("--dts-start-at-xll requires an active XLL asset");
                start.kind = DtsHdKind::mix;
            } else {
                if (const auto error = selection.apply(unit, bytes); !error.empty())
                    throw std::runtime_error(std::string(error));
                if (!unit.has_core()) throw std::runtime_error("expected a Core-backed XLL presentation");
                acquire(unit);
                if (!waiting) start.kind = xll_kind(unit.asset().xll);
            }
            if (!waiting) return start;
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
             [this, &path, stream, presentation, selected](std::span<const uint8_t> first, int rate) {
                 const auto unit = inspect(first, 0, 0, presentation, rate);
                 if (!unit.rate) throw std::runtime_error("missing initial DTS-HD static fields");
                 const auto track_rate = static_cast<unsigned>(rate);
                 // A standalone Core can advertise its base clock with
                 // embedded X96. ExSS tracks declare the asset clock even
                 // when this reader explicitly selects compatible Core.
                 if (!unit.requires_presentation() && unit.rate != track_rate &&
                     !(unit.core_clock && unit.core_rate == track_rate))
                     throw std::runtime_error("DTS-HD access unit disagrees with the track sample rate");
                 variable_clock_ = unit.core_clock;
                 pending_xll_ = unit.kind == DtsHdKind::pending_xll;
                 mix_preroll_ = unit.mix_preroll;
                 high_rate_ = unit.rate != unit.core_rate;
                 auto hz = unit.output_rate(selected.value_or(unit.kind));
                 if (selected && unit.needs_core_clock(*selected))
                     hz = first_core_format(path, stream, presentation).rate;
                 const auto ticks = uint64_t{unit.frames} * hz;
                 if (ticks % unit.rate) throw std::runtime_error("DTS-HD duration is not an integral number of samples");
                 const auto count = static_cast<unsigned>(ticks / unit.rate);
                 TimedAudioInput::AuClock clock{hz, count};
                 if (unit.directory_entry) {
                     clock.dts = unit.directory_entry;
                 } else if (unit.construction) {
                     clock.dts = DtsSampleEntry{unit.rate, unit.construction, unit.channel_mask, false};
                 } else if (unit.core_clock && unit.kind != DtsHdKind::hra) {
                     const auto code = unit.kind == DtsHdKind::x96 ? 4u : unit.kind == DtsHdKind::es ? 2u : 1u;
                     clock.dts = DtsSampleEntry{unit.rate, code, 0, false};
                 } else if (unit.kind == DtsHdKind::xll) {
                     clock.dts = DtsSampleEntry{unit.rate, 17, unit.channel_mask, false};
                 }
                 return clock;
             }) {}

std::span<const uint8_t> DtsHdInput::next(bool continuation) {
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
    auto frames = input_.frames_per_au();
    auto n = remaining_.size();
    if (variable_clock_ || input_.packet_samples() != frames) {
        const auto unit = inspect(remaining_, input_.packet_position(), offset_);
        n = unit.bytes;
        frames = unit.samples_at(input_.sample_rate(), frames);
    }
    remaining_ = remaining_.subspan(n);
    if (!continuation) {
        windows_.clear();
        frames_ = 0;
    }
    frames_ += frames;
    for (auto left = frames; left;) {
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
