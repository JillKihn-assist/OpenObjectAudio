// SPDX-License-Identifier: Apache-2.0
#include "lbr.hpp"
#include "hd_layout.hpp"
#include "lbr_bits.hpp"
#include "lbr_clock.hpp"
#include "lbr_lfe.hpp"
#include "lbr_residual.hpp"
#include "lbr_synthesis.hpp"
#include "lbr_tones.hpp"

#include <bit>
#include <numeric>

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
Config initialization(Bytes data) {
    constexpr unsigned rates[]{8000, 16000, 32000, 0, 0, 22050, 44100, 0, 0, 0, 12000, 24000, 48000};
    lbr::Bits bits(data);
    const unsigned code = bits.read(8);
    if (code >= std::size(rates) || !rates[code]) throw "invalid_dts_lbr_rate"sv;
    const auto rate = rates[code];
    const auto groups = bits.read(16);
    if ((bits.read(16) >> 8) != 8) throw "unsupported_dts_lbr_version"sv;
    const auto flags = bits.read(8);
    const auto clock = lbr_clock(rate, flags);
    if (!clock.frames) throw "unsupported_dts_lbr_bandlimit"sv;
    if (flags & 0x40) throw "unsupported_dts_lbr_multichannel_downmix"sv;
    if ((groups & ~0xfu) || !(groups & 7)) throw "unsupported_dts_lbr_speakers"sv;
    if (bool(flags & 2) != bool(groups & 8)) throw "invalid_dts_lbr_lfe_flag"sv;
    const auto high = bits.read(8);
    const auto original = bits.read(16) | ((high & 15) << 16);
    return {rate, groups, flags & 1 ? 24u : 16u, original, clock, bool(flags & 0x20)};
}

struct Chunk {
    unsigned id;
    Bytes data;
};

// Section 9.4.2. The length is big endian even though fields inside
// the audio chunks are little endian.
Chunk take_chunk(Bytes& input) {
    const unsigned tag = input.front();
    const unsigned header = tag & 0x80 ? 3 : 2;
    if (input.size() < header) {
        // §9.8 allows the last null chunk to omit its length. Either
        // header form can be followed by just the remaining zero fill.
        if ((tag & 127) || !std::ranges::all_of(input.subspan(1), [](auto b) { return b == 0; }))
            throw "truncated_dts_lbr_chunk_header"sv;
        input = {};
        return {};
    }
    const unsigned size = header == 3 ? (unsigned{input[1]} << 8) | input[2] : input[1];
    if (size > input.size() - header) throw "truncated_dts_lbr_chunk"sv;
    const auto payload = input.subspan(header, size);
    input = input.subspan(header + size);
    return {tag & 127, payload};
}

lbr::Chunks frame_chunks(Bytes data, unsigned full_channels) {
    if (data.empty()) throw "truncated_dts_lbr_frame"sv;
    const auto frame = data;
    auto [id, payload] = take_chunk(data);
    if (id != 4 && id != 6) throw "invalid_dts_lbr_frame_id"sv;
    if (!std::ranges::all_of(data, [](auto b) { return b == 0; }))
        throw "unsupported_dts_lbr_trailing_data"sv;
    if (id == 4) {
        if (payload.size() < 2) throw "truncated_dts_lbr_checksum"sv;
        const unsigned check = (unsigned{payload[0]} << 8) | payload[1];
        const auto header = frame.first(frame.size() - data.size() - payload.size());
        payload = payload.subspan(2);
        const auto sum = std::accumulate(header.begin(), header.end(), 0u);
        if ((std::accumulate(payload.begin(), payload.end(), sum) & 0xffff) != check)
            throw "invalid_dts_lbr_checksum"sv;
    }
    lbr::Chunks chunks{};
    while (!payload.empty()) {
        const auto chunk = take_chunk(payload);
        const unsigned key = chunk.id;
        if (key == 0 || key == 1 || key == 12 || key == 13) continue;
        if (key >= 48 && key < 112) {
            if ((key & 15) >= (full_channels + 1) / 2) throw "invalid_dts_lbr_pair"sv;
        } else if (key != 10 && key != 11 && key != 14 && (key < 16 || key > 27)) {
            throw "unsupported_dts_lbr_chunk"sv;
        }
        if (chunk.data.empty() || !chunks[key].empty()) throw "invalid_dts_lbr_chunk"sv;
        chunks[key] = chunk.data;
    }
    return chunks;
}
} // namespace

struct LbrDecoder::State {
    HdLayout layout;
    Config config;
    lbr::Tones tones;
    lbr::Residual residual;
    lbr::Lfe subwoofer;
    std::vector<lbr::Synthesis> filters;

    DtsPcmResult render(const DtsAccessUnitResult& unit, Bytes data, std::size_t header) {
        if (header == 16) {
            const auto next = initialization(data.subspan(5, 11));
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
        const auto chunks = frame_chunks(data.subspan(header), coded);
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

LbrDecoder::LbrDecoder() = default;
LbrDecoder::~LbrDecoder() = default;
LbrDecoder::LbrDecoder(const LbrDecoder& other)
    : state_(other.state_ ? std::make_unique<State>(*other.state_) : nullptr), failed_(other.failed_) {}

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
    const auto& asset = unit.hd.assets[0];
    if (unit.has_core() || !unit.has_hd() ||
        asset.component_mask != static_cast<unsigned>(DtsHdComponentKind::lbr))
        return {.error = "expected one standalone LBR component", .failure = Failure::unsupported};
    if (!state_) state_ = std::make_unique<State>();
    if (const auto error = configure_hd(unit, state_->layout); !error.empty())
        return {.error = error, .failure = Failure::unsupported};
    const auto& component = asset.components[0];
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
