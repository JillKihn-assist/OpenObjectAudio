// SPDX-License-Identifier: Apache-2.0
#include "lbr.hpp"
#include "hd_layout.hpp"
#include "lbr_clock.hpp"
#include "lbr_frame.hpp"
#include "lbr_lfe.hpp"
#include "lbr_residual.hpp"
#include "lbr_synthesis.hpp"
#include "lbr_tones.hpp"

#include <algorithm>
#include <bit>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using lbr::Bytes;
using Failure = DtsDecodeFailure;

struct Config {
    unsigned rate{}, groups{}, bits{}, bitrate{};
    LbrClock clock;
    bool stereo_downmix{};
    bool operator==(const Config&) const = default;
};

// ETSI TS 102 114 Tables 9-1..7 and 9-11. The residual profile is
// selected by the original bitrate, before any transport rate reduction.
Config initialization(const lbr::Initialization& init) {
    const auto rate = init.rate, groups = init.groups, flags = init.flags;
    if (!rate) throw "invalid_dts_lbr_rate"sv;
    if ((init.version >> 8) != 8) throw "unsupported_dts_lbr_version"sv;
    const auto clock = lbr_clock(rate, flags);
    if (!clock.frames) throw "unsupported_dts_lbr_bandlimit"sv;
    if (flags & 0x40) throw "unsupported_dts_lbr_multichannel_downmix"sv;
    if ((groups & ~0xfu) || !(groups & 7)) throw "unsupported_dts_lbr_speakers"sv;
    if (bool(flags & 2) != bool(groups & 8)) throw "invalid_dts_lbr_lfe_flag"sv;
    return {rate, groups, flags & 1 ? 24u : 16u, init.original_bitrate, clock, bool(flags & 0x20)};
}

} // namespace

struct LbrDecoder::State {
    HdLayout layout;
    unsigned asset_index{};
    Config config;
    lbr::Tones tones;
    lbr::Residual residual;
    lbr::Lfe subwoofer;
    std::vector<lbr::Synthesis> filters;

    DtsPcmResult render(const DtsAccessUnitResult& unit, Bytes data, std::size_t header) {
        if (header == 16) {
            const auto next = initialization(lbr::read_initialization(data.first<16>()));
            if (config.rate && config != next) throw "unsupported_dts_lbr_config_change"sv;
            config = next;
        } else if (!config.rate) {
            throw "unsupported_dts_lbr_missing_init"sv;
        }
        const auto [rate, groups, bits, bitrate, clock, stereo_downmix] = config;
        const auto [frames, coded_frames] = clock;
        const auto channels = static_cast<unsigned>(std::popcount(groups) + std::popcount(groups & 6));
        const bool have_lfe = groups & 8;
        const auto full = channels - have_lfe;
        if (!layout.matches(unit, frames, rate) || layout.rate != rate || bits > layout.bits ||
            layout.channels != channels || (layout.groups && groups != layout.groups))
            throw "invalid_dts_lbr_layout"sv;

        // The leading stereo mix provides replacement residuals. It has
        // coded channel numbers but no separate speaker in the original bed.
        const auto first = stereo_downmix ? 2u : 0u;
        const auto coded = first + full;
        const auto chunks = lbr::frame_chunks(data.subspan(header), (coded + 1) / 2);
        if (have_lfe != !chunks[10].empty()) throw "invalid_dts_lbr_lfe_chunk"sv;
        if (stereo_downmix != !chunks[11].empty()) throw "invalid_dts_lbr_downmix_chunk"sv;
        std::vector<float> lines(coded_frames * coded), bands(coded_frames * coded);
        tones.decode(chunks, coded, lines);
        residual.decode(chunks, coded, rate, bitrate, bands, clock);
        filters.resize(full);
        std::vector<float> pcm(frames * channels);
        for (unsigned i = 0; i < full; ++i) {
            const auto offset = (first + i) * coded_frames;
            filters[i].process(std::span(lines).subspan(offset, coded_frames),
                               std::span(bands).subspan(offset, coded_frames),
                               std::span(pcm).subspan(i * frames, frames));
        }
        if (have_lfe) subwoofer.decode(chunks[10], bits, std::span(pcm).last(frames));

        // LBR codes the front pair, surround pair, then any unpaired
        // centre. LFE is carried separately. Expose host speaker order.
        using enum SpeakerRole;
        DtsPcmResult result;
        result.profile = DtsPcmProfile::express;
        result.frames = frames;
        result.sample_rate = rate;
        result.channels = channels;
        result.pcm.resize(pcm.size());
        const auto emit = [&](unsigned source, SpeakerRole role) {
            const auto dest = result.speakers.size();
            result.speakers.push_back(role);
            for (unsigned t = 0; t < frames; ++t)
                result.pcm[t * channels + dest] = pcm[source * frames + t];
        };
        if (groups & 2) {
            emit(0, front_left);
            emit(1, front_right);
        }
        if (groups & 1) emit(full - 1, centre);
        if (have_lfe) emit(full, SpeakerRole::lfe);
        if (groups & 4) {
            const auto surround = groups & 2 ? 2u : 0u;
            emit(surround, surround_left);
            emit(surround + 1, surround_right);
        }
        return result;
    }
};

LbrDecoder::LbrDecoder(std::optional<unsigned> presentation) : presentation_(presentation) {}
LbrDecoder::~LbrDecoder() = default;
LbrDecoder::LbrDecoder(const LbrDecoder& other)
    : presentation_(other.presentation_), state_(other.state_ ? std::make_unique<State>(*other.state_) : nullptr),
      failed_(other.failed_) {}

void LbrDecoder::reset() noexcept {
    state_.reset();
    failed_ = false;
}

DtsPcmResult LbrDecoder::decode(Bytes bytes) {
    if (failed_) return {.error = "DTS Express decoder requires reset", .failure = Failure::backend};
    failed_ = true;
    const auto unit = inspect_dts_access_unit(bytes, true);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = Failure::framing, .error_offset = unit.byte_offset};
    if (unit.has_core() || !unit.has_hd())
        return {.error = "expected one standalone LBR component", .failure = Failure::unsupported};

    // Table 7-2 selects assets by ID. Descriptor and payload order can
    // change while the chosen programme keeps its predictor history.
    const auto& hd = unit.hd;
    if (!presentation_ && (hd.presentation_count != 1 || hd.asset_count != 1))
        return {.error = "DTS Express requires an explicit presentation", .failure = Failure::unsupported};
    const auto index = presentation_.value_or(0);
    if (index >= hd.presentation_count)
        return {.error = "DTS Express presentation unavailable", .failure = Failure::unsupported};
    const auto mask = hd.static_fields ? hd.presentations[index].asset_masks[0] : 1u;
    if (!std::has_single_bit(mask))
        return {.error = "expected one active DTS Express asset", .failure = Failure::unsupported};
    const auto id = static_cast<unsigned>(std::countr_zero(mask));
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    const auto selected = std::ranges::find(assets, id, &DtsHdAsset::index);
    if (id >= hd.asset_count || selected == assets.end() ||
        selected->component_mask != static_cast<unsigned>(DtsHdComponentKind::lbr))
        return {.error = "expected an independent LBR asset", .failure = Failure::unsupported};
    if (!state_) state_ = std::make_unique<State>();
    if (state_->layout.clock && state_->asset_index != id)
        return {.error = "DTS Express presentation changed asset", .failure = Failure::unsupported};
    if (const auto error = state_->layout.configure(hd, *selected); !error.empty())
        return {.error = error, .failure = Failure::unsupported};
    state_->asset_index = id;
    const auto& component = selected->components[0];
    try {
        auto result = state_->render(unit, bytes.subspan(component.byte_offset, component.byte_count),
                                     component.header_bytes);
        failed_ = false;
        return result;
    } catch (std::string_view error) {
        return {.error = error, .failure = error.starts_with("unsupported_") ? Failure::unsupported : Failure::corrupt,
                .error_offset = component.byte_offset};
    }
}

} // namespace ooa::dts
