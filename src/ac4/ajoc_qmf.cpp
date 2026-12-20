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

// TS 103 190-1 Table 188, in frame_rate_index order. SIMPLE mode
// retains six QMF slots (§5.7.1), independent of the transform length.
struct Alignment { unsigned pcm, controls; };
constexpr Alignment alignment[]{
    {288,1}, {288,1}, {352,1}, {96,1}, {96,1}, {960,2}, {960,2},
    {1056,2}, {672,2}, {672,2}, {1312,4}, {864,4}, {864,4}, {352,1}
};
static_assert(std::size(alignment) == frame_lengths.size());
} // namespace

AjocQmf::AjocQmf(unsigned fullband_upmix, bool lfe, unsigned index) : samples_(internal_samples(index)) {
    const auto [pcm, controls] = alignment[index];
    // The first controlled hop starts at origin in the IMDCT stream.
    // Remove the bank pair's 577-sample peak delay relative to half a
    // transform. Process enough whole hops to supply the FIR's right wing.
    const auto origin = controls * samples_ - pcm - 6 * hop;
    const auto trim = samples_ / 2 + 577 - origin;
    const auto right = index == 13 ? 0 : Resampler::radius;
    preview_ = (trim + right + hop - 1) / hop;
    const auto ahead = origin + preview_ * hop;
    lookahead_ = priming_ = (ahead + samples_ - 1) / samples_;
    history_ = lookahead_ * samples_ - ahead;
    if (right) resampler_.emplace(index, fullband_upmix + lfe);
    for (unsigned ch = 0; ch < channels + lfe; ++ch) analysis_.emplace_back(ajoc::qwin);
    for (unsigned o = 0; o < fullband_upmix + lfe; ++o) synthesis_.emplace_back(ajoc::qwin);
    current_.dry.resize(fullband_upmix);
    input_.resize((history_ + samples_) * analysis_.size());
    carry_.resize((preview_ * hop - trim) * synthesis_.size());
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

std::vector<float> AjocQmf::emit(std::span<const float> input) {
    const auto inputs = analysis_.size();
    const bool lfe = inputs > channels;
    const auto objects = synthesis_.size();
    const auto carry = carry_.size() / objects;
    const auto slots = samples_ / hop;
    std::vector<float> output(priming_ ? 0 : samples_ * objects);
    const auto checked = [](double x) { return pcm_sample(x, PcmOverflow::filter); };
    if (!priming_) std::ranges::transform(carry_, output.begin(), checked);
    auto current = input_.begin() + history_ * inputs;
    if (input.empty()) std::fill(current, input_.end(), 0.f);
    else std::ranges::copy(input, current);
    Downmix downmix;
    std::array<double, hop> pcm;
    const AjocFrame hold{};
    for (unsigned i = 0; i < slots; ++i) {
        for (unsigned ch = 0; ch < inputs; ++ch) {
            for (unsigned n = 0; n < hop; ++n) pcm[n] = input_[(i * hop + n) * inputs + ch];
            analysis_[ch].process(pcm, downmix[ch]);
        }
        // At 120 fps the preview alone spans more than a whole AU.
        // Before the first control only analysis runs; after the last
        // control an unfinished ramp continues through the closing overlap.
        const auto slot = i + preview_;
        if (slot / slots < priming_) continue;
        const auto frame = slot / slots - priming_;
        advance(frame < pending_.size() ? pending_[frame].control : hold, slot % slots);

        const auto synthesize = [&](unsigned o, const Bands& bands) {
            synthesis_[o].process(bands, pcm);
            for (unsigned n = 0; n < hop; ++n) {
                const auto position = carry + i * hop + n;
                if (position >= samples_)
                    carry_[(position - samples_) * objects + o] = pcm[n];
                else if (!priming_)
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
    std::copy(input_.begin() + samples_ * inputs, input_.end(), input_.begin());
    if (priming_) {
        --priming_;
        return {};
    }
    const auto interval = pending_.front().interval;
    pending_.pop_front();
    if (!resampler_) return output;
    // The right wing is silence at a splice or EOS, even if the QMF
    // filter tail itself continues beyond the final programme sample.
    const auto end = output.size();
    if (!pending_.empty()) {
        output.resize(end + Resampler::radius * objects);
        std::transform(carry_.begin(), carry_.begin() + Resampler::radius * objects,
                       output.begin() + end, checked);
    }
    const std::span<const float> all(output);
    return resampler_->convert(all.first(end), interval, all.subspan(end));
}

std::vector<float> AjocQmf::push(std::span<const float> input, AjocFrame frame, FrameClock::Interval interval) {
    if (pending_.empty()) {
        const auto count = frame.layout.count;
        current_.wet.resize(current_.dry.size() * count);
        current_.pre.resize(count);
        wet_.reserve(count);
        for (unsigned d = 0; d < count; ++d)
            if (frame.layout.enabled[d]) wet_.emplace_back().index = d;
    }
    pending_.push_back({std::move(frame), interval});
    return emit(input);
}

std::vector<float> AjocQmf::finish(std::span<const float> tail) {
    if (pending_.empty()) return {};
    while (priming_) {
        (void)emit(tail);
        tail = {};
    }
    return emit(tail);
}

} // namespace ooa::ac4
