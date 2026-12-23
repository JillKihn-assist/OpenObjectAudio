// SPDX-License-Identifier: Apache-2.0
#include "dts_hd_input.hpp"
#include "media.hpp"
#include "../dts/hd_layout.hpp"
#include <bit>
#ifdef OOA_CLI_DTS
#include "dts_raw.hpp"
#include "../dts/core_span.hpp"
#include "../dts/hd_objects.hpp"
#include "../dts/height.hpp"
#include "../dts/speaker_masks.hpp"
#include "../dts/xll_buffer.hpp"
#include <algorithm>
#include <array>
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
        // The asset clock and extension remain identifiable even when
        // only the Core sync word is present. AMODE needs the full Core.
        const auto construction = construction_for(asset);
        const bool pending = has(xll) && (asset.xll_delay_frames || !asset.xll.navi_bytes);
        const auto kind = construction == 20 ? DtsHdKind::hra :
                          construction != 21 ? DtsHdKind::pending_core :
                          pending ? DtsHdKind::pending_xll : xll_kind(asset.xll);
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = kind,
                .buffered_xll = pending || asset.xll_buffer_bytes != 0,
                .channel_mask = has(xll) ? dts_groups() : asset.channel_mask,
                .construction = construction, .split_core = true};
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
                .core_rate = base.sample_rate, .core_frames = base.samples, .construction = construction,
                .incompatible_core = pending && ooa::dts::xll_requires_preroll(unit)};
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
                  std::optional<unsigned> presentation = {}, int container_rate = 0,
                  ooa::dts::ExssStatics *history = nullptr) {
#ifdef OOA_CLI_DTS
    auto unit = history ? ooa::dts::inspect_exss_chain(bytes, true, *history)
                        : ooa::dts::inspect_exss_chain(bytes, true);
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
        unsigned pending_cores{};
        if (mix) mixed_xll(unit, bytes, mask, [&](const auto &part) {
            const auto &asset = part.asset();
            if (asset.xll_delay_frames || !asset.xll.navi_bytes) {
                pending = true;
                preroll |= ooa::dts::xll_requires_preroll(part);
                if (!part.has_core() && asset.components[0].kind == ooa::DtsHdComponentKind::core)
                    pending_cores |= 1u << asset.index;
            }
        });
        // Selecting a separate primary can discard the directory.
        const bool split_mix = mix && std::ranges::any_of(assets, [&](const auto &asset) {
            const auto &first = asset.components[0];
            return (mask & (1u << asset.index)) && first.kind == ooa::DtsHdComponentKind::core &&
                   first.sync_distance != 1;
        });
        const auto error = mix ? ooa::dts::ExssSelection::select_asset(unit, bytes, std::countr_zero(mask))
                               : ooa::dts::ExssSelection{presentation}.apply(unit, bytes);
        if (!error.empty()) throw std::runtime_error(std::string(error));
        result = classify(unit);
        if (mix) {
            result.kind = DtsHdKind::mix;
            result.buffered_xll = pending;
            result.mix_preroll = preroll;
            result.pending_mix_cores = pending_cores;
            result.split_core = split_mix;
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

bool dts(const AVCodecParameters &codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO && codec.codec_id == AV_CODEC_ID_DTS;
}
} // namespace

// Counting can run ahead by one Matroska Block. Keep the AU boundaries
// from that pass so each ExSS layer inherits its own preceding directory.
struct DtsHdInput::PacketCounter {
    std::deque<Interval> &intervals;
    ooa::dts::ExssStatics history{};

    int64_t operator()(const AVPacket &packet, int rate, unsigned frames_per_au) {
        std::span<const uint8_t> bytes(packet.data, packet.size);
        int64_t count = 0;
        while (!bytes.empty()) {
            const auto unit = inspect(bytes, packet.pos, packet.size - bytes.size(), {}, 0, &history);
            const auto frames = unit.samples_at(static_cast<unsigned>(rate), frames_per_au);
            intervals.push_back({static_cast<unsigned>(unit.bytes), frames});
            count += frames;
            bytes = bytes.subspan(unit.bytes);
        }
        return count;
    }
};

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
                                std::optional<unsigned> presentation, std::optional<unsigned> mix_asset) {
#ifdef OOA_CLI_DTS
    // The main cursor validates the edits and fragment index once its
    // output clock is known. Here only the first coding window is needed.
    std::optional<InputFile> probe;
    Packet packet;
    std::ifstream file;
    if (!stream) file.open(path, std::ios::binary);
    if (stream || TimedAudioInput::recognizes(file)) {
        probe.emplace(path, stream, PacketCodec{"DTS-HD", dts, nullptr, true});
        packet = make_packet();
    }
    DtsRawInput raw(file, probe ? std::nullopt : ooa::dts::read_hd_file(file));
    std::span<const uint8_t> bytes;
    ooa::dts::CoreSpan span;
    ooa::dts::ExssSelection selection{presentation};
    for (;;) {
        if (!probe) bytes = raw.next().unit;
        else if (bytes.empty() && probe->read_demuxed(packet.get()))
            bytes = {packet->data, static_cast<size_t>(packet->size)};
        if (bytes.empty()) throw std::runtime_error("DTS track ended before the first complete Core frame");
        auto unit = ooa::dts::inspect_exss_chain(bytes, true, selection.statics);
        if (unit.status != ooa::DtsProbeStatus::frame_ready) throw std::runtime_error(std::string(unit.error));
        const auto au = bytes.first(unit.consumed_bytes);
        const auto error = mix_asset ? ooa::dts::ExssSelection::select_asset(unit, au, *mix_asset)
                                     : selection.apply(unit, au);
        if (!error.empty()) throw std::runtime_error(std::string(error));
        if (const auto error = span.push(unit, au); !error.empty())
            throw std::runtime_error(std::string(error));
        if (unit.has_core()) {
            // The last fragment can omit the layout from the sync AU.
            // A compatible bed and a wider XLL bed may share a clock.
            if (!unit.hd.static_fields) {
                auto &asset = unit.asset();
                asset.sample_rate = span.layout().rate;
                asset.channels = span.layout().channels;
                asset.channel_mask = span.layout().groups;
            }
            return {unit.core.sample_rate, unit.core.audio_mode == 1 ? DtsHdKind::dual_mono : DtsHdKind::core,
                    ooa::dts::xll_requires_preroll(unit)};
        }
        bytes = bytes.subspan(unit.consumed_bytes);
    }
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

bool DtsHdUnit::needs_mix_preroll(const std::filesystem::path &path, std::optional<unsigned> stream) const {
    if (mix_preroll) return true;
    for (auto mask = pending_mix_cores; mask; mask &= mask - 1)
        if (first_core_format(path, stream, {}, std::countr_zero(mask)).xll_preroll) return true;
    return false;
}

void DtsHdUnit::resolve_core(const std::filesystem::path &path, std::optional<unsigned> stream,
                             std::optional<unsigned> presentation, DtsHdKind selected) {
    mix_preroll = needs_mix_preroll(path, stream);
    if (needs_core_clock(selected) || (kind == DtsHdKind::pending_xll && split_core)) {
        const auto core = first_core_format(path, stream, presentation);
        core_rate = core.rate;
        incompatible_core = core.xll_preroll;
    }
}

bool DtsHdUnit::needs_xll_preroll(DtsHdKind selected, const DtsXllStart *start) const {
    if (selected == DtsHdKind::mix) return mix_preroll;
    if (kind != DtsHdKind::pending_xll) return false;
    // A change of element set or layout must occur at a delivery boundary.
    const bool grouped = start ? start->inside_core : construction == 21;
    if (selected == DtsHdKind::objects) return grouped;
    if (selected == DtsHdKind::ma || selected == DtsHdKind::native_auto)
        return rate != core_rate || (grouped && incompatible_core);
    return selected == DtsHdKind::fixed_heights;
}

DtsXllStart first_xll_presentation(const std::filesystem::path &path, std::optional<unsigned> stream,
                                   std::optional<unsigned> presentation, DtsHdKind kind) {
#ifdef OOA_CLI_DTS
    std::optional<DtsHdInput> probe;
    std::ifstream file;
    if (stream) probe.emplace(path, stream, presentation);
    else file.open(path, std::ios::binary);
    DtsRawInput raw(file, probe ? std::nullopt : ooa::dts::read_hd_file(file));
    DtsXllStart start;
    // The XLL queue runs on physical AU boundaries. Core references are
    // reconstructed later by the reader, after the last fragment arrives.
    struct Timing {
        ooa::dts::XllBuffer buffer;
        ooa::dts::HdLayout layout;
    };
    std::array<Timing, 32> timings; // Four ExSS layers, eight logical asset IDs each.
    ooa::dts::ExssSelection selection{presentation};
    unsigned mix_rate{};
    try {
        for (;;) {
            const auto bytes = probe ? probe->next() : raw.next().unit;
            if (bytes.empty()) throw std::runtime_error("DTS track ended before the first lossless XLL frame");
            auto unit = ooa::dts::inspect_exss_chain(bytes, true, selection.statics);
            if (unit.status != ooa::DtsProbeStatus::frame_ready) throw std::runtime_error(std::string(unit.error));
            bool waiting{};
            std::optional<unsigned> frames;
            const auto acquire = [&](ooa::DtsAccessUnitResult &part) {
                auto &asset = part.asset();
                auto &[buffer, layout] = timings[asset.index];
                if (const auto error = layout.configure(part.hd, asset); !error.empty())
                    throw std::runtime_error(std::string(error));
                const auto due = buffer.select(asset, bytes.subspan(part.exss_offset));
                // Every XLL contributes the same duration, measured on
                // the primary asset's output clock even during preroll.
                const auto rate = mix_rate ? mix_rate : layout.rate;
                const auto count = ooa::dts::exss_samples(layout.duration, layout.clock, rate);
                if (!count || !layout.matches(part, *count, rate) || (frames && *frames != *count))
                    throw std::runtime_error("DTS-HD preroll duration mismatch");
                frames = count;
                waiting |= due.frame.empty();
            };
            if (kind == DtsHdKind::mix) {
                // Advance every buffer, including assets that are already
                // producing frames while another is still accumulating data.
                if (!presentation || *presentation >= unit.hd.presentation_count)
                    throw std::runtime_error("unsupported_dts_exss_presentation");
                const auto mask = unit.hd.presentations[*presentation].asset_masks[0];
                if (std::popcount(mask) < 2)
                    throw std::runtime_error("--dts-native-mix requires a multi-asset programme");
                if (!mix_rate) mix_rate = probe ? probe->sample_rate() : dts_hd_unit(bytes, presentation).rate;
                mixed_xll(unit, bytes, mask, acquire);
                if (!frames) throw std::runtime_error("--dts-start-at-xll requires an active XLL asset");
                start.kind = DtsHdKind::mix;
            } else {
                if (const auto error = selection.apply(unit, bytes); !error.empty())
                    throw std::runtime_error(std::string(error));
                const auto &component = unit.asset().components[0];
                if (!unit.has_core() && component.kind != ooa::DtsHdComponentKind::core)
                    throw std::runtime_error("expected a Core-backed XLL presentation");
                acquire(unit);
                if (!waiting) {
                    start.kind = xll_kind(unit.asset().xll);
                    start.inside_core = component.kind == ooa::DtsHdComponentKind::core && !component.sync_present;
                }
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
    : input_(path, stream, {"DTS-HD", dts, PacketCounter{intervals_}, true},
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
                 const auto kind = selected.value_or(unit.kind);
                 initial_ = unit;
                 initial_.resolve_core(path, stream, presentation, kind);
                 const auto hz = initial_.output_rate(kind);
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
    const auto [bytes, frames] = intervals_.front();
    intervals_.pop_front();
    const auto au = remaining_.first(bytes);
    remaining_ = remaining_.subspan(bytes);
    windows_.clear();
    frames_ = frames;
    for (auto left = frames_; left;) {
        const auto slice = input_.take(left);
        if (slice.keep) windows_.push_back({samples_, samples_ + slice.frames});
        left -= slice.frames;
        samples_ += slice.frames;
    }
    return au;
}

std::span<const uint8_t> DtsHdInput::retry() {
    if (!pending_.empty()) windows_ = std::move(pending_.back().windows);
    pending_.clear();
    return packet_.subspan(offset_, packet_.size() - remaining_.size() - offset_);
}

void DtsHdInput::queue_current() {
    pending_.push_back({{source_offset(), packets_ - 1, offset_, input_.packet_position(), input_.packet_pts()},
                        elementary_ + offset_, frames_, std::move(windows_)});
}

DtsHdInput::Origin DtsHdInput::deliver(const ooa_frame_info &info, unsigned aus, bool probe_clock) {
    aus = std::max(1u, aus);
    if (aus > pending_.size()) throw std::runtime_error("decoded DTS-HD frame exceeds queued access units");
    const auto first = pending_.front().origin;
    unsigned frames{};
    for (unsigned i = 0; i < aus; ++i) {
        auto &part = pending_.front();
        frames += part.frames;
        if (!i) windows_ = std::move(part.windows);
        else windows_.insert(windows_.end(), part.windows.begin(), part.windows.end());
        pending_.pop_front();
    }
    // A catalogue probe can use the directory clock instead of the
    // selected asset clock. The elapsed time must still agree exactly.
    if (uint64_t{info.sample_count} * sample_rate() != uint64_t{frames} * info.sample_rate ||
        (!probe_clock && info.sample_rate != sample_rate()))
        throw std::runtime_error("decoded DTS-HD frame disagrees with track clock");
    return first;
}

std::optional<uint64_t> DtsHdInput::map_byte(uint64_t byte) const {
    for (auto it = pending_.rbegin(); it != pending_.rend(); ++it)
        if (it->byte <= byte) return it->origin.source + (byte - it->byte);
    return {};
}

uint64_t DtsHdInput::source_offset() const {
    if (input_.matroska()) return elementary_ + offset_;
    if (input_.packet_position() < 0) throw std::runtime_error("missing MP4 sample position");
    return static_cast<uint64_t>(input_.packet_position()) + offset_;
}
} // namespace cli
