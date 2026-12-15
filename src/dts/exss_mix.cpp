// SPDX-License-Identifier: Apache-2.0
#include "exss_mix.hpp"

#include "core.hpp"
#include "hd_gain.hpp"
#include "speaker_masks.hpp"
#ifdef OOA_HAVE_DTS_LBR
#include "lbr.hpp"
#endif

#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>
#include <variant>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using Bytes = std::span<const std::uint8_t>;
using Decoder = std::variant<CoreDecoder, XllBedDecoder
#ifdef OOA_HAVE_DTS_LBR
                             , LbrDecoder
#endif
                             >;
using Output = CoreDecoder::Output;

enum class Source { core, matrix_input, es, x96, hra, ma, xll, express };

Source source(const DtsAccessUnitResult& unit) {
    using enum DtsHdComponentKind;
    const auto mask = unit.asset().component_mask;
    if (unit.has_hd() && !unit.asset().one_to_one) {
        if (!unit.asset().representation_type && mask == static_cast<unsigned>(core)) return Source::matrix_input;
        throw "unsupported_dts_mix_representation"sv;
    }
    if (mask & static_cast<unsigned>(xll)) return unit.has_core() ? Source::ma : Source::xll;
    if (mask == static_cast<unsigned>(lbr)) return Source::express;
    if (!unit.has_core()) throw "unsupported_dts_mix_source"sv;
    if (mask & (static_cast<unsigned>(xxch) | static_cast<unsigned>(x96) | static_cast<unsigned>(xbr)))
        return Source::hra;
    if (mask & ~0x01fu) throw "unsupported_dts_mix_components"sv;
    if (!unit.core.extension_present) return Source::core;
    if (unit.core.extension_id == 0) return Source::es;
    if (unit.core.extension_id == 2) return Source::x96;
    if (unit.core.extension_id == 6) return Source::hra;
    throw "unsupported_dts_mix_core_extension"sv;
}

Decoder make_decoder(Source kind) {
    switch (kind) {
    case Source::core: return CoreDecoder{Output::core};
    case Source::matrix_input: return CoreDecoder{Output::matrix_input};
    case Source::es: return CoreDecoder{Output::es};
    case Source::ma: return CoreDecoder{Output::xll};
    case Source::xll: return XllBedDecoder{};
#ifdef OOA_HAVE_DTS_HRA
    case Source::hra: return CoreDecoder{Output::hra};
#endif
#if defined(OOA_HAVE_DTS_X96) && defined(OOA_HAVE_DTS_VQ)
    case Source::x96: return CoreDecoder{Output::x96};
#endif
#ifdef OOA_HAVE_DTS_LBR
    case Source::express: return LbrDecoder{};
#endif
    default: throw "unsupported_dts_mix_decoder"sv;
    }
}

// Table 7-10 uses increasing group bits, left then right within each pair.
// Decoded planes use the library's playback order (for example FL, FR, C).
struct Channels {
    unsigned groups{};
    std::vector<unsigned> order;

    explicit Channels(const std::vector<SpeakerRole>& roles) : order(roles.size()) {
        unsigned mask{};
        for (const auto role : roles) mask |= hd_speaker(role).bit;
        groups = xll_speaker_groups(mask);
        if (!groups || std::popcount(mask) != static_cast<int>(roles.size()))
            throw "unsupported_dts_mix_speakers"sv;
        std::iota(order.begin(), order.end(), 0u);
        std::ranges::stable_sort(order, {}, [&](unsigned ch) { return hd_speaker(roles[ch]).group; });
    }
};

unsigned field(BitReader& reader, unsigned width) {
    std::uint64_t value{};
    if (!reader.read(width, value)) throw "short_dts_mix_field"sv;
    return static_cast<unsigned>(value);
}

// TS 102 114 C.5 and C.6. Coefficients use Q15, final gain uses Q20.
int q15(unsigned index) { return static_cast<int>(std::lround(32768 * downmix_magnitude(index))); }

int gain(BitReader& reader) {
    const auto code = field(reader, 6);
    if (code > 61) throw "invalid_dts_mix_scale"sv;
    return code ? q15(4 * (code - 1)) : 0;
}

constexpr int unity = 1 << 15;
constexpr int post_unity = 1 << 20;
struct Gains {
    std::vector<int> main, send;
    int post{post_unity};
};

unsigned configuration(const DtsHdFrame& hd, unsigned groups) {
    const auto layouts = std::span(hd.mix_groups).first(hd.mix_count);
    const auto config = std::ranges::find(layouts, groups);
    if (config == layouts.end()) throw "unsupported_dts_mix_output_layout"sv;
    return static_cast<unsigned>(config - layouts.begin());
}

std::vector<int> scales(const DtsHdMix& mix, Bytes header, unsigned index, const Channels& out) {
    BitReader bits(header);
    if (!bits.skip(mix.scale_bits[index])) throw "short_dts_mix_scales"sv;
    std::vector<int> result(out.order.size());
    if (mix.per_channel) {
        for (auto ch : out.order) result[ch] = gain(bits);
    } else std::ranges::fill(result, gain(bits));
    return result;
}

// Controls for the full decoded bed (first map for each configuration).
// Every row and column is kept in PCM order, including zero sends, so
// changing a sparse map ramps a disappearing route down to zero.
Gains read_gains(const DtsHdMix& mix, Bytes header, unsigned index, const Channels& out,
                 const std::vector<SpeakerRole>& dest, const std::vector<SpeakerRole>& src) {
    if (mix.external || (mix.matrix && (mix.drc_mode == 3 || mix.drc_code)))
        throw "unsupported_dts_mix_external_or_drc"sv;
    Gains gains;
    gains.main = scales(mix, header, index, out);
    gains.send.resize(dest.size() * src.size());
    if (mix.direct) {
        for (unsigned i = 0; i < src.size(); ++i) {
            const auto it = std::ranges::find(dest, src[i]);
            if (it == dest.end()) throw "unsupported_dts_mix_direct_speaker"sv;
            const auto ch = it - dest.begin();
            gains.send[i * dest.size() + ch] = mix.secondary ? unity : gains.main[ch];
        }
        if (!mix.secondary) std::ranges::fill(gains.main, unity);
        return gains;
    }
    if (!mix.post_gain || mix.post_gain > 60) throw "invalid_dts_mix_post_gain"sv;
    if (mix.post_gain != 30)
        gains.post = static_cast<int>((q15(mix.post_gain) * 5827066LL + 512) >> 10);
    BitReader maps(header);
    if (!maps.skip(mix.map_bits[index])) throw "short_dts_mix_map"sv;
    const Channels in(src);
    for (const auto i : in.order) {
        auto mask = field(maps, static_cast<unsigned>(dest.size()));
        for (auto ch : out.order) {
            if (mask & 1) gains.send[i * dest.size() + ch] = gain(maps);
            mask >>= 1;
        }
    }
    return gains;
}

// C.7. Sample zero retains the previous value. Round signed changes
// toward the higher integer on a tie, including descending envelopes.
int ramp(int from, int to, unsigned sample, unsigned count) {
    if (from == to) return to;
    return static_cast<int>(((count - sample) * std::int64_t{from} +
                             sample * std::int64_t{to} + count / 2) / count);
}

void combine(DtsPcmResult& main, const DtsPcmResult& extra, const Gains& previous, const Gains& current,
             bool last) {
    for (unsigned i = 0; i < main.frames; ++i) {
        const auto interpolate = [&](int a, int b) { return ramp(a, b, i, main.frames); };
        const auto post = last ? interpolate(previous.post, current.post) : post_unity;
        for (unsigned c = 0; c < main.channels; ++c) {
            auto& value = main.pcm[i * main.channels + c];
            double sum = double(value) * interpolate(previous.main[c], current.main[c]);
            for (unsigned s = 0; s < extra.channels; ++s) {
                const auto at = s * main.channels + c;
                const auto weight = interpolate(previous.send[at], current.send[at]);
                sum += double(extra.pcm[i * extra.channels + s]) * weight;
            }
            value = static_cast<float>(sum * post * 0x1p-35);
        }
    }
}

struct Voice {
    Source kind;
    Decoder decoder;
    std::vector<SpeakerRole> roles;
    Gains gains;
    explicit Voice(Source k) : kind(k), decoder(make_decoder(k)) {}
};
} // namespace

struct ExssMixDecoder::State {
    unsigned mask{}, rate{};
    std::vector<Voice> voices;
    std::optional<Channels> outputs;
    bool failed{};

    DtsPcmResult render(const DtsAccessUnitResult& au, Bytes bytes, unsigned selected) {
        const auto& hd = au.hd;
        if (selected >= hd.presentation_count) throw "unsupported_dts_exss_presentation"sv;
        const auto active = hd.presentations[selected].asset_masks[0];
        if (std::popcount(active) < 2 || !hd.mix_count) throw "unsupported_dts_mix_directory"sv;
        if (mask && active != mask) throw "unsupported_dts_mix_asset_change"sv;
        if (!mask) {
            mask = active;
            voices.reserve(std::popcount(active));
        }

        DtsPcmResult output;
        const auto header = bytes.subspan(au.exss_offset, hd.header_bytes);
        unsigned stage{}, config{}, secondary{};
        for (auto pending = active; pending; pending &= pending - 1, ++stage) {
            const auto id = std::countr_zero(pending);
            auto part = au;
            if (const auto error = ExssSelection::select_asset(part, bytes, id); !error.empty()) throw error;
            const auto& asset = part.asset();
            const auto& mix = asset.mix;
            if (mix.secondary && ++secondary > 1) throw "unsupported_dts_mix_multiple_secondary"sv;
            const auto kind = source(part);
            if (stage == voices.size()) voices.emplace_back(kind);
            auto& voice = voices[stage];
            if (voice.kind != kind) throw "unsupported_dts_mix_codec_change"sv;
            auto pcm = std::visit([&](auto& decoder) {
                return decoder.decode_asset(part, bytes, false);
            }, voice.decoder);
            if (!pcm) return pcm;
            if (pcm.compatibility_fallback ||
                (std::holds_alternative<XllBedDecoder>(voice.decoder) &&
                 std::get<XllBedDecoder>(voice.decoder).muted()))
                throw "unsupported_dts_mix_incomplete_asset"sv;
            if (voice.roles.empty()) voice.roles = pcm.speakers;
            if (pcm.speakers != voice.roles) throw "unsupported_dts_mix_layout_change"sv;
            if (!rate) rate = pcm.sample_rate;
            if (pcm.sample_rate != rate || (stage && pcm.frames != output.frames))
                throw "unsupported_dts_mix_clock"sv;
            if (!stage) {
                if (mix.secondary || mix.matrix || kind == Source::matrix_input)
                    throw "unsupported_dts_mix_primary_control"sv;
                output = std::move(pcm);
                const bool first = !outputs;
                if (first) outputs.emplace(output.speakers);
                config = configuration(hd, outputs->groups);
                auto& prev = voice.gains.main;
                if (mix.direct || !prev.empty()) {
                    // A control arriving after unscaled AUs starts at unity.
                    if (prev.empty() && !first) prev.assign(output.channels, unity);
                    auto update = mix.direct ? scales(mix, header, config, *outputs) : std::vector<int>{};
                    const auto& next = mix.direct ? update : prev;
                    const auto& prior = first ? next : prev;
                    for (unsigned i = 0; i < output.frames; ++i)
                        for (unsigned c = 0; c < output.channels; ++c)
                            output.pcm[i * output.channels + c] *= ramp(prior[c], next[c], i, output.frames) * 0x1p-15f;
                    if (mix.direct) prev = std::move(update);
                }
                continue;
            }
            // Absent dynamic metadata reuses the last settings for this
            // logical asset, even after descriptor reordering.
            const bool last = std::has_single_bit(pending);
            if (mix.direct || mix.matrix) {
                auto next = read_gains(mix, header, config, *outputs, output.speakers, pcm.speakers);
                combine(output, pcm, voice.gains.main.empty() ? next : voice.gains, next, last);
                voice.gains = std::move(next);
            } else {
                if (voice.gains.main.empty()) throw "unsupported_dts_mix_missing_controls"sv;
                combine(output, pcm, voice.gains, voice.gains, last);
            }
        }
        output.profile = DtsPcmProfile::exss_mix;
        return output;
    }
};

ExssMixDecoder::ExssMixDecoder(unsigned presentation) : selection_{presentation} {}
ExssMixDecoder::~ExssMixDecoder() = default;
ExssMixDecoder::ExssMixDecoder(const ExssMixDecoder& other)
    : selection_(other.selection_), state_(other.state_ ? std::make_unique<State>(*other.state_) : nullptr) {}

void ExssMixDecoder::reset() noexcept {
    state_.reset();
    selection_.asset_id.reset();
}

unsigned ExssMixDecoder::asset_mask() const noexcept { return state_ ? state_->mask : 0; }

DtsPcmResult ExssMixDecoder::decode(Bytes bytes, bool) try {
    if (!state_) state_ = std::make_unique<State>();
    if (state_->failed) return {.error = "DTS mix decoder requires reset", .failure = DtsDecodeFailure::backend};
    state_->failed = true;
    const auto unit = inspect_programmes(bytes, true);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = DtsDecodeFailure::framing, .error_offset = unit.byte_offset};
    auto result = state_->render(unit, bytes, *selection_.presentation);
    if (result) {
        selection_.asset_id = std::countr_zero(state_->mask);
        state_->failed = false;
    }
    return result;
} catch (std::string_view error) {
    return packet_failure(error);
}

} // namespace ooa::dts
