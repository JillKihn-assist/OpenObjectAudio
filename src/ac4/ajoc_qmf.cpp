// SPDX-License-Identifier: Apache-2.0
#include "ajoc_qmf.hpp"
#include "frame_clock.hpp"
#include "pcm.hpp"
#include <ooa_ac4_ajoc.hpp>

#include <algorithm>
#include <utility>

namespace ooa::ac4 {
namespace {
constexpr unsigned hop = 64;
constexpr unsigned samples = internal_samples(13);
constexpr unsigned slots = samples / hop;
constexpr unsigned channels = ajoc_channels;
using Bands = std::array<std::complex<double>, hop>;
using Downmix = std::array<Bands, channels + 1>; // Optional LFE follows the five fullband inputs.

Bands apply_row(const AjocRow& row, const Downmix& downmix) {
    Bands result{};
    for (unsigned ch = 0; ch < channels; ++ch)
        for (unsigned sb = 0; sb < hop; ++sb)
            result[sb] += row[ch][sb] * downmix[ch][sb];
    return result;
}

// Part 1 Table 188 and §5.7.1. In SIMPLE mode the six QMF history slots
// commute with analysis. One frame of control delay puts the first input
// hop at IMDCT sample 1312. The bank pair peaks at 577, so trimming 289
// samples after synthesis aligns sample 0 with the half-frame IMDCT origin.
constexpr unsigned delay = 352 + 6 * hop;
constexpr unsigned trim = delay + 577 - samples / 2;
constexpr unsigned preview = (trim + hop - 1) / hop;
constexpr unsigned history = delay - preview * hop;
constexpr unsigned carry = preview * hop - trim;
} // namespace

AjocQmf::AjocQmf(unsigned fullband_upmix, bool lfe) {
    for (unsigned ch = 0; ch < channels + lfe; ++ch) analysis_.emplace_back(ajoc::qwin);
    for (unsigned o = 0; o < fullband_upmix + lfe; ++o) synthesis_.emplace_back(ajoc::qwin);
    current_.dry.resize(fullband_upmix);
    samples_.resize((history + samples) * analysis_.size());
    carry_.resize(carry * synthesis_.size());
}

void AjocQmf::advance(const AjocFrame& frame, unsigned slot) {
    // Part 2 §6.3.6.4.2 counts start_pos as the first interpolated slot.
    // Retarget from the last applied value even during an unfinished ramp.
    for (const auto& point : frame.points) {
        if (point.start != slot) continue;
        target_ = point.matrix;
        remaining_ = point.length;
    }
    if (!remaining_) return;
    if (remaining_ == 1) {
        current_ = target_;
    } else {
        const auto ramp = [&](AjocGains& gains, const AjocGains& target) {
            for (unsigned sb = 0; sb < hop; ++sb)
                gains[sb] += (target[sb] - gains[sb]) / remaining_;
        };
        for (unsigned ch = 0; ch < channels; ++ch) {
            for (unsigned o = 0; o < current_.dry.size(); ++o)
                ramp(current_.dry[o][ch], target_.dry[o][ch]);
            for (unsigned d = 0; d < current_.pre.size(); ++d)
                ramp(current_.pre[d][ch], target_.pre[d][ch]);
        }
        for (unsigned i = 0; i < current_.wet.size(); ++i) ramp(current_.wet[i], target_.wet[i]);
    }
    --remaining_;
}

std::vector<float> AjocQmf::emit(std::span<const float> input, const AjocFrame& next) {
    // A whole number of hops covers the synthesis trim. Preserve the
    // surplus samples for the following AU, including on the first push.
    const auto inputs = analysis_.size();
    const bool lfe = inputs > channels;
    const auto objects = synthesis_.size();
    std::vector<float> output(pending_ ? samples * objects : 0);
    if (pending_)
        std::transform(carry_.begin(), carry_.end(), output.begin(),
                       [](double x) { return pcm_sample(x, PcmOverflow::filter); });
    std::ranges::copy(input, samples_.data() + history * inputs);
    Downmix downmix;
    std::array<double, hop> pcm;
    for (unsigned i = 0; i < slots; ++i) {
        for (unsigned ch = 0; ch < inputs; ++ch) {
            for (unsigned n = 0; n < hop; ++n) pcm[n] = samples_[(i * hop + n) * inputs + ch];
            analysis_[ch].process(pcm, downmix[ch]);
        }
        const auto slot = i + preview;
        if (slot >= slots) advance(next, slot - slots);
        else if (pending_) advance(*pending_, slot);
        else continue; // Prime analysis before the first control slot.

        const auto synthesize = [&](unsigned o, const Bands& bands) {
            synthesis_[o].process(bands, pcm);
            for (unsigned n = 0; n < hop; ++n) {
                const auto position = carry + i * hop + n;
                if (position >= samples)
                    carry_[(position - samples) * objects + o] = pcm[n];
                else if (pending_)
                    output[position * objects + o] = pcm_sample(pcm[n], PcmOverflow::filter);
            }
        };
        // Part 2 §§5.7.2.1–3, 6.2.3.4. Static audio_data_chan places
        // LFE last in SIMPLE order. With only dynamic upmix objects there
        // are no L/R/C bed slots before its unmodified QMF signal.
        if (lfe) synthesize(0, downmix[channels]);

        // Part 2 §5.7.3.6. Each enabled decorrelator filters one shared
        // input per slot, including slots with a zero target gain.
        for (auto& signal : wet_) {
            signal.bands = apply_row(current_.pre[signal.index], downmix);
            signal.filter.process(signal.index, signal.bands);
        }
        for (unsigned o = 0; o < current_.dry.size(); ++o) {
            auto mixed = apply_row(current_.dry[o], downmix);
            for (const auto& signal : wet_) {
                const auto& gains = current_.wet[o * current_.pre.size() + signal.index];
                for (unsigned sb = 0; sb < hop; ++sb)
                    mixed[sb] += gains[sb] * signal.bands[sb];
            }
            synthesize(o + lfe, mixed);
        }
    }
    std::ranges::copy(input.last(history * inputs), samples_.begin());
    return output;
}

std::vector<float> AjocQmf::push(std::span<const float> input, AjocFrame frame) {
    if (!pending_) {
        const auto count = frame.layout.count;
        current_.wet.resize(current_.dry.size() * count);
        current_.pre.resize(count);
        wet_.reserve(count);
        for (unsigned d = 0; d < count; ++d)
            if (frame.layout.enabled[d]) wet_.emplace_back().index = d;
    }
    auto output = emit(input, frame);
    pending_ = std::move(frame);
    return output;
}

std::vector<float> AjocQmf::finish(std::span<const float> tail) {
    if (!pending_) return {};
    auto output = emit(tail, {}); // Continue the last ramp through the synthesis trim.
    pending_.reset();
    return output;
}

} // namespace ooa::ac4
