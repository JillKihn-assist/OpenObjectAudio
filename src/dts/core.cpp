// SPDX-License-Identifier: Apache-2.0
#include "core.hpp"

#include <algorithm>
#include <utility>

namespace ooa::dts {
namespace {
using enum SpeakerRole;
using Failure = DtsDecodeFailure;

// C.3.5 pair algebra on the synthesized Q23 samples. This preserves
// each filter's rounding before the Core signal is added to XLL residuals.
void sum_difference(std::span<CorePlane> planes, std::size_t left) {
    auto& a = planes[left].samples;
    auto& b = planes[left + 1].samples;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto sum = a[i], difference = b[i];
        a[i] = std::clamp(sum + difference, -8388608, 8388607);
        b[i] = std::clamp(sum - difference, -8388608, 8388607);
    }
}

DtsPcmResult interleave(unsigned rate, unsigned frames, std::span<const CorePlane> planes) {
    DtsPcmResult result;
    result.profile = DtsPcmProfile::core;
    result.sample_rate = rate;
    result.frames = frames;
    result.channels = static_cast<unsigned>(planes.size());
    result.pcm.resize(frames * planes.size());
    constexpr SpeakerRole order[]{front_left, front_right, centre, lfe, surround_left, surround_right, back_centre};
    for (auto role : order) {
        const auto plane = std::ranges::find(planes, role, &CorePlane::role);
        if (plane == planes.end()) continue;
        const auto dest = result.speakers.size();
        for (unsigned i = 0; i < frames; ++i)
            result.pcm[i * planes.size() + dest] = static_cast<float>(plane->samples[i]) * 0x1p-23f;
        result.speakers.push_back(role);
    }
    return result;
}
} // namespace

void CoreDecoder::reset() noexcept { *this = CoreDecoder(output_); }

DtsPcmResult CoreDecoder::decode(std::span<const std::uint8_t> bytes) try {
    if (failed_) return {.error = "DTS Core decoder requires reset", .failure = Failure::backend};
    failed_ = true;
    const auto unit = inspect_dts_access_unit(bytes, true);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = Failure::framing, .error_offset = unit.byte_offset};
    const auto& frame = unit.core;
    if (!unit.has_core() || frame.termination || frame.blocks % 8 || frame.encoder_version > 7)
        return {.error = "expected a DTS Core frame of complete subsubframes",
                .failure = Failure::unsupported};
    // The compatible mix is sufficient only for explicit Core playback.
    // XLL residuals can reference the extra channels or the higher rate.
    if (frame.extension_present && output_ != Output::core)
        return {.error = "unsupported DTS-HD dependency on a Core extension", .failure = Failure::unsupported};
    if (rate_ && (mode_ != frame.audio_mode || rate_ != frame.sample_rate || lff_ != frame.lfe))
        return {.error = "DTS Core configuration changed, reset required", .failure = Failure::unsupported};
    const auto bands = subbands_.decode(frame);
    const auto roles = bands.roles;
    if (!rate_) {
        rate_ = frame.sample_rate;
        mode_ = frame.audio_mode;
        lff_ = frame.lfe;
        filters_.resize(roles.size());
    }
    std::vector<CorePlane> planes;
    planes.reserve(roles.size() + (lff_ != 0));
    for (std::size_t ch = 0; ch < roles.size(); ++ch) {
        auto& plane = planes.emplace_back(roles[ch], std::vector<std::int32_t>(frame.samples));
        auto pcm = std::span(plane.samples);
        for (const auto& block : bands.channels[ch]) {
            filters_[ch].synthesize(block, bands.perfect, pcm.first<32>());
            pcm = pcm.subspan(32);
        }
    }
    if (bands.sum_front) sum_difference(planes, roles.front() == centre ? 1 : 0);
    if (bands.sum_surround) sum_difference(planes, roles.size() - 2);
    if (lff_ && output_ == Output::core) {
        planes.push_back({lfe, std::vector<std::int32_t>(frame.samples)});
        lfe_.synthesize(bands.lfe, lff_, planes.back().samples);
    }
#ifdef OOA_HAVE_DTS_VQ
    // Keep the XLL reference warm even when this AU codes LFE independently.
    if (lff_ == 2 && output_ != Output::core) {
        planes.push_back({lfe, std::vector<std::int32_t>(frame.samples)});
        lfe_.reference(bands.lfe, planes.back().samples);
    }
#endif
    // Every Core frame advances the filter bank, including AUs whose
    // XLL channels are all independent. A later residual uses that history.
    auto result = output_ == Output::core ? interleave(rate_, frame.samples, planes) :
                  bed_.decode(unit, bytes.subspan(unit.exss_offset), planes);
    if ((output_ == Output::objects || output_ == Output::fixed_heights) && result) {
        HdExtension extension;
        const auto presentation = output_ == Output::objects ? DtsPresentation::hd_expanded_sources
                                                              : DtsPresentation::automatic;
        if (auto error = unfold_.prepare(unit, bytes.subspan(unit.exss_offset), bed_.layout(), presentation, extension))
            return *error;
        if (output_ == Output::fixed_heights && !extension.fixed.present)
            return {.error = "expected a fixed four-channel DTS height extension",
                    .failure = Failure::unsupported_heights, .error_offset = unit.exss_offset};
        result = unfold_.apply(std::move(result), unit, extension);
    }
    failed_ = !result;
    return result;
} catch (std::string_view error) {
    return {.error = error, .failure = error.starts_with("unsupported_") ? Failure::unsupported : Failure::corrupt};
}

} // namespace ooa::dts
