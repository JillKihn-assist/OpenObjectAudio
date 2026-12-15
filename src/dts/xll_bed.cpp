// SPDX-License-Identifier: Apache-2.0
#include "xll_bed.hpp"
#include "hd_gain.hpp"
#include "xll.hpp"
#include "xll_synthesis.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <utility>

namespace ooa::dts {
namespace {
using Failure = DtsDecodeFailure;
using enum SpeakerRole;

// TS 102 114 Tables 6-22 and 7-10. The XLL mask has one bit per
// speaker. The ExSS group mask uses a single bit for a left/right pair.
constexpr struct {
    unsigned bit, group;
    SpeakerRole role;
} order[] = {
    {0x002, 0x002, front_left}, {0x004, 0x002, front_right},
    {0x001, 0x001, centre},     {0x020, 0x008, lfe},
    {0x008, 0x004, surround_left}, {0x010, 0x004, surround_right},
    {0x040, 0x010, back_centre},
    {0x200, 0x800, side_left},  {0x400, 0x800, side_right},
    {0x080, 0x040, rear_left},  {0x100, 0x040, rear_right},
};

// Only the side + rear 7.1 presentation uses Core surrounds for Lss/Rss.
// In layouts with dedicated Ls/Rs, those references belong to Ls/Rs.
SpeakerRole core_role(SpeakerRole role, unsigned bed_mask) {
    if (bed_mask == 0x7a7) {
        if (role == side_left) return surround_left;
        if (role == side_right) return surround_right;
    }
    return role;
}

using Wide = std::int64_t;

Wide rounded(Wide value, unsigned shift) {
    return (value + ((Wide{1} << shift) / 2)) >> shift;
}

// TS 102 114 C.9. A zero magnitude code means silence.
double magnitude(unsigned code) {
    const unsigned level = code & 255;
    return level ? downmix_magnitude(level - 1) : 0;
}

// The matrix is triangular in transmission order. Each supplementary
// set contributes to earlier sets, never to its own source signals.
struct Hierarchy {
    static constexpr unsigned max_channels = 8;
    std::array<Wide, max_channels> inverse{};
    Wide removal[max_channels][max_channels]{};

    Hierarchy(std::span<const xll::ChannelSet> sets, unsigned total, bool upper = false) {
        inverse.fill(65536);
        std::array<Wide, max_channels> forward;
        forward.fill(32768);
        // Account for outer scaling before evaluating each inner downmix.
        // At most two factors (100x each) enter any Core reference.
        for (auto it = sets.rbegin(); it != sets.rend(); ++it) {
            total -= it->channels;
            if (!it->downmix || (upper && !it->upper_downmix)) continue;
            auto fields = *it->downmix;
            for (unsigned dest = 0; dest < total; ++dest) {
                const auto code = fields.read(9);
                const auto gain = magnitude(code);
                const Wide inv = std::lround(65536 / gain);
                const Wide sign = code & 256 ? 1 : -1;
                for (unsigned ch = 0; ch < it->channels; ++ch) {
                    const auto source = total + ch;
                    const auto coeff = fields.read(9);
                    const Wide weight = std::lround(32768 * magnitude(coeff));
                    // Round the local magnitude before applying the row sign.
                    const auto local = rounded(inv * weight, 16) * (coeff & 256 ? 1 : -1);
                    const auto scaled = rounded(local * inverse[dest], 16);
                    removal[source][dest] = rounded(scaled * forward[source], 15);
                }
                inverse[dest] = rounded(inverse[dest] * sign * inv, 16);
                forward[dest] = rounded(forward[dest] * sign * std::lround(32768 * gain), 15);
            }
        }
    }

    // §8.6.2. Reverse the embedded mixes from the lowest set upwards.
    // A folded plane can exceed full scale until the last subtraction.
    void restore(std::span<std::int32_t> pcm, unsigned frames) const {
        for (unsigned source = 1; source < pcm.size() / frames; ++source) {
            for (unsigned dest = 0; dest < source; ++dest) {
                const auto gain = removal[source][dest];
                if (!gain) continue;
                for (unsigned i = 0; i < frames; ++i) {
                    auto& sample = pcm[dest * frames + i];
                    const auto value = sample - rounded(gain * pcm[source * frames + i], 15);
                    if (!std::in_range<std::int32_t>(value)) throw std::string_view("dts_xll_overflow");
                    sample = static_cast<std::int32_t>(value);
                }
            }
        }
    }
};

// §8.5.5 restores the original channel order before the lossy signals are combined.
void add_core(std::span<const CorePlane> core, SpeakerRole role, const xll::ChannelSet& set, unsigned ch,
              Wide inverse) {
    const auto reference = std::ranges::find(core, role, &CorePlane::role);
    auto samples = set.pcm[ch];
    if (reference == core.end() || reference->samples.size() != samples.size())
        throw std::string_view("unsupported_dts_xll_core_binding");

    // Scale before quantizing the reference. Saturation applies to the
    // high word only, so the assembled low bits remain unchanged.
    const unsigned shift = set.split[ch].shift;
    const unsigned drop = 24 - set.bits + shift;
    for (unsigned i = 0; i < samples.size(); ++i) {
        const auto scaled = rounded(reference->samples[i] * inverse, 16);
        const auto high = std::clamp<Wide>(rounded(scaled, drop), -8388608, 8388607);
        const auto combined = samples[i] + high * (Wide{1} << shift);
        if (!std::in_range<std::int32_t>(combined)) throw std::string_view("dts_xll_overflow");
        samples[i] = static_cast<std::int32_t>(combined);
    }
}

// TS 102 114 §7.5. A standalone AU awaiting its lossless payload still
// occupies one ExSS interval. Only an explicit speaker map can bind it.
DtsPcmResult mute_interval(const HdLayout& layout) {
    const auto frames = exss_samples(layout.duration, layout.clock, layout.rate);
    if (!frames) return {.error = "fractional XLL sample count", .failure = Failure::corrupt};
    if (*frames > 8192 || layout.rate > 192000 || layout.channels > Hierarchy::max_channels)
        return {.error = "unsupported XLL mute interval", .failure = Failure::unsupported};
    DtsPcmResult result;
    unsigned groups{};
    for (const auto& channel : order) {
        if (!(channel.group & layout.groups)) continue;
        groups |= channel.group;
        result.speakers.push_back(channel.role);
    }
    if (groups != layout.groups || result.speakers.size() != layout.channels)
        return {.error = "XLL mute requires a complete ExSS speaker map", .failure = Failure::unsupported};
    result.profile = DtsPcmProfile::hd_ma;
    result.sample_rate = layout.rate;
    result.channels = layout.channels;
    result.frames = *frames;
    result.pcm.resize(result.frames * result.channels);
    return result;
}

DtsPcmResult decode_bed(const DtsAccessUnitResult& unit, xll::Bytes exss, const HdLayout& layout,
                        std::span<const CorePlane> core) try {
    const auto& asset = unit.hd.assets[0];
    const auto& component = asset.components[0];
    const auto& frame = asset.xll;
    if (!frame.navi_bytes ||
        frame.channel_sets > xll::max_sets || !frame.direct_speaker_mask || !frame.bands || frame.bands > 2)
        return {.error = "expected one complete one- or two-band XLL frame with direct speaker masks",
                .failure = Failure::unsupported};
    if (frame.has_core_residual && core.empty())
        return {.error = "XLL residual requires decoded Core PCM", .failure = Failure::unsupported};

    const auto samples = frame.samples_per_segment * frame.segments;
    const auto frames = samples * frame.bands;
    if (layout.rate != frame.band_rate * frame.bands || !layout.matches(unit, frames, layout.rate))
        return {.error = "DTS access unit duration mismatch", .failure = Failure::corrupt};

    // A direct mask from the AU parser has one unique bit per coded channel
    // across all sets. Bound the allocation before constructing plane views.
    if (frames > 8192 || layout.channels > Hierarchy::max_channels ||
        static_cast<unsigned>(std::popcount(frame.direct_speaker_mask)) != layout.channels)
        return {.error = "unsupported DTS-HD XLL bed size", .failure = Failure::unsupported};
    unsigned groups{}, active{};
    for (const auto& channel : order) {
        if (channel.bit & frame.direct_speaker_mask) groups |= channel.group;
    }
    for (const auto& channel : order) {
        if (channel.group & groups) active |= channel.bit;
    }
    if (active != frame.direct_speaker_mask || (layout.groups && groups != layout.groups))
        return {.error = "unsupported or inconsistent XLL speaker assignment", .failure = Failure::unsupported};

    auto data = exss.subspan(component.byte_offset, component.byte_count).subspan(component.header_bytes);
    std::array<xll::ChannelSet, xll::max_sets> sets;
    auto used = std::span(sets).first(frame.channel_sets);
    std::vector<std::int32_t> pcm(layout.channels * frames);
    const auto plane_size = layout.channels * samples;
    auto planes = std::span(pcm).first(plane_size);
    auto upper = std::span(pcm).subspan(plane_size);
    unsigned preceding{};
    for (auto& set : used) {
        set = xll::read_set(data, frame, layout.rate, xll::Carrier::bed, preceding);
        preceding += set.channels;
        if (set.primary != (&set == used.data()))
            return {.error = "expected one primary XLL set followed by supplementary feeds",
                    .failure = Failure::unsupported};
        // ExSS reports the asset ceiling. The set carries its effective
        // precision independently of its 16- or 24-bit storage width.
        if (set.bits > layout.bits)
            return {.error = "XLL precision exceeds ExSS maximum", .failure = Failure::corrupt};
        for (auto& plane : std::span(set.pcm).first(set.channels)) {
            plane = planes.first(samples);
            planes = planes.subspan(samples);
        }
        if (set.bands == 2) {
            for (auto& plane : std::span(set.upper.pcm).first(set.channels)) {
                plane = upper.first(samples);
                upper = upper.subspan(samples);
            }
        }
    }
    if (std::ranges::any_of(used, [](const auto& s) { return s.downmix.has_value(); }) &&
        std::ranges::any_of(used, [&](const auto& s) { return s.bits != used.front().bits; }))
        throw std::string_view("unsupported_dts_xll_downmix_precision");

    // The following height/object extension, if any, is outside the coded bed.
    xll::decode_segments(data, frame, used, xll::Carrier::bed);

    const Hierarchy mix(used, layout.channels);
    DtsPcmResult result;
    result.profile = DtsPcmProfile::hd_ma;
    result.frames = frames;
    result.channels = layout.channels;
    result.sample_rate = layout.rate;
    unsigned first{};
    for (const auto& set : used) {
        for (const auto& channel : order) {
            if (!(channel.bit & set.speaker_mask)) continue;
            const auto ch = static_cast<unsigned>(std::popcount(set.speaker_mask & (channel.bit - 1)));
            if (set.residual_mask & (1u << ch))
                add_core(core, core_role(channel.role, frame.direct_speaker_mask), set, ch, mix.inverse[first + ch]);
        }
        first += set.channels;
    }
    mix.restore(std::span(pcm).first(plane_size), samples);
    std::vector<std::int32_t> joined;
    if (frame.bands == 2) {
        const Hierarchy upper_mix(used, layout.channels, true);
        upper_mix.restore(std::span(pcm).subspan(plane_size), samples);
        // Decimator states use the original channel order and the upper
        // band's embedded mix. Reverse that mix before the first rotation.
        std::array<std::int32_t, 7 * Hierarchy::max_channels> history{};
        auto cursor = history.begin();
        for (const auto& set : used)
            for (const auto& row : std::span(set.history).first(set.channels))
                cursor = std::copy(row.begin(), row.end(), cursor);
        upper_mix.restore(std::span(history).first(7 * layout.channels), 7);
        cursor = history.begin();
        for (auto& set : used)
            for (auto& row : std::span(set.history).first(set.channels)) {
                std::copy_n(cursor, row.size(), row.begin());
                cursor += row.size();
            }
        joined.resize(frames);
    }
    result.pcm.resize(pcm.size());
    for (const auto& channel : order) {
        for (const auto& set : used) {
            if (!(channel.bit & set.speaker_mask)) continue;
            const auto ch = static_cast<unsigned>(std::popcount(set.speaker_mask & (channel.bit - 1)));
            std::span<const std::int32_t> signal = set.pcm[ch];
            if (frame.bands == 2) {
                xll::synthesize(signal, set.upper.pcm[ch], set.history[ch], joined);
                signal = joined;
            }
            const auto limit = 1 << (set.bits - 1);
            const auto scale = std::ldexp(1.0f, 1 - static_cast<int>(set.bits));
            const auto dest = result.speakers.size();
            for (unsigned i = 0; i < frames; ++i) {
                const auto sample = signal[i];
                if (sample < -limit || sample >= limit) throw std::string_view("dts_xll_pcm_range");
                result.pcm[i * layout.channels + dest] = static_cast<float>(sample) * scale;
            }
            result.speakers.push_back(channel.role);
        }
    }
    return result;
} catch (std::string_view error) {
    return {.error = error, .failure = error.starts_with("unsupported_") ? Failure::unsupported : Failure::corrupt};
}
} // namespace

DtsPcmResult XllBedDecoder::decode(xll::Bytes bytes) {
    return consume(bytes, false, false);
}

std::string_view XllBedDecoder::preroll(xll::Bytes bytes) {
    return consume(bytes, true, false).error;
}

DtsPcmResult XllBedDecoder::standalone(xll::Bytes bytes, bool preroll) {
    return consume(bytes, preroll, true);
}

DtsPcmResult XllBedDecoder::consume(xll::Bytes bytes, bool preroll, bool standalone_only) try {
    auto unit = inspect_dts_access_unit(bytes, true);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = Failure::framing, .error_offset = unit.byte_offset};
    if (standalone_only && unit.has_core())
        return {.error = "standalone XLL expects ExSS without Core", .failure = Failure::unsupported};
    auto exss = bytes.subspan(unit.exss_offset);
    if (const auto error = select(unit, exss); !error.empty())
        return {.error = error, .failure = Failure::unsupported};
    if (waiting_) {
        if (preroll) return {};
        if (!unit.has_core()) return mute_interval(layout_);
        return {.error = "initial XLL delay requires Core playback or preroll", .failure = Failure::unsupported};
    }
    auto result = decode_selected(unit, exss, {});
    if (!result) return result;
    delivered_ |= !preroll;
    // The first due AU after a standalone stream change ramps from
    // zero to unity. A cold start has no transition to fade.
    if (fade_pending_) {
        fade_pending_ = false;
        fade_in_ = true;
        for (unsigned i = 0; i < result.frames; ++i) {
            const float gain = static_cast<float>(i) / static_cast<float>(result.frames - 1);
            for (unsigned c = 0; c < result.channels; ++c)
                result.pcm[i * result.channels + c] *= gain;
        }
    }
    return result;
} catch (std::string_view error) {
    return packet_failure(error);
}

std::string_view XllBedDecoder::select(DtsAccessUnitResult& unit, xll::Bytes& exss) {
    if (!unit.has_hd()) return "expected an XLL extension substream";
    if (const auto error = configure_hd(unit, layout_); !error.empty()) return error;
    auto& asset = unit.hd.assets[0];
    const auto selection = buffer_.select(asset, exss);
    exss = selection.frame;
    if (!matches_components(unit, static_cast<unsigned>(DtsHdComponentKind::xll)))
        return "unsupported_dts_xll_components";
    waiting_ = exss.empty();
    fade_in_ = false;
    fade_pending_ = !unit.has_core() && (selection.switched || fade_pending_);
    return {};
}

DtsPcmResult XllBedDecoder::decode_selected(const DtsAccessUnitResult& unit, xll::Bytes exss,
                                            std::span<const CorePlane> core) {
    return decode_bed(unit, exss, layout_, core);
}

} // namespace ooa::dts
