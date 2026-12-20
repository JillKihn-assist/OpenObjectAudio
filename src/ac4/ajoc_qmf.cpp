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
constexpr unsigned channels = 5;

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

AjocQmf::AjocQmf(unsigned upmix) {
    for (unsigned ch = 0; ch < channels; ++ch) analysis_.emplace_back(ajoc::qwin);
    for (unsigned o = 0; o < upmix; ++o) synthesis_.emplace_back(ajoc::qwin);
    current_.resize(upmix);
    samples_.resize((history + samples) * channels);
    carry_.resize(carry * upmix);
}

void AjocQmf::advance(const AjocFrame& frame, unsigned slot) {
    // Part 2 §6.3.6.4.2 counts start_pos as the first interpolated slot.
    // Retarget from the last applied value even during an unfinished ramp.
    for (const auto& point : frame.points) {
        if (point.start != slot) continue;
        target_ = point.rows;
        remaining_ = point.length;
    }
    if (!remaining_) return;
    if (remaining_ == 1) {
        current_ = target_;
    } else {
        for (unsigned o = 0; o < current_.size(); ++o)
            for (unsigned ch = 0; ch < channels; ++ch)
                for (unsigned sb = 0; sb < hop; ++sb) {
                    auto& value = current_[o][ch][sb];
                    value += (target_[o][ch][sb] - value) / remaining_;
                }
    }
    --remaining_;
}

std::vector<float> AjocQmf::emit(std::span<const float> input, const AjocFrame& next) {
    // A whole number of hops covers the synthesis trim. Preserve the
    // surplus samples for the following AU, including on the first push.
    const auto objects = synthesis_.size();
    std::vector<float> output(pending_ ? samples * objects : 0);
    if (pending_)
        std::transform(carry_.begin(), carry_.end(), output.begin(),
                       [](double x) { return pcm_sample(x, PcmOverflow::filter); });
    std::copy(input.begin(), input.end(), samples_.begin() + history * channels);
    using Bands = std::array<std::complex<double>, hop>;
    std::array<Bands, channels> downmix;
    std::array<double, hop> pcm;
    for (unsigned i = 0; i < slots; ++i) {
        for (unsigned ch = 0; ch < channels; ++ch) {
            for (unsigned n = 0; n < hop; ++n) pcm[n] = samples_[(i * hop + n) * channels + ch];
            analysis_[ch].process(pcm, downmix[ch]);
        }
        const auto slot = i + preview;
        if (slot >= slots) advance(next, slot - slots);
        else if (pending_) advance(*pending_, slot);
        else continue; // Prime analysis before the first control slot.

        // Part 2 §5.7.3.6, dry submatrix. Each output has its own history.
        for (unsigned o = 0; o < objects; ++o) {
            Bands mixed{};
            for (unsigned ch = 0; ch < channels; ++ch)
                for (unsigned sb = 0; sb < hop; ++sb)
                    mixed[sb] += current_[o][ch][sb] * downmix[ch][sb];
            synthesis_[o].process(mixed, pcm);
            for (unsigned n = 0; n < hop; ++n) {
                const auto position = carry + i * hop + n;
                if (position >= samples)
                    carry_[(position - samples) * objects + o] = pcm[n];
                else if (pending_)
                    output[position * objects + o] = pcm_sample(pcm[n], PcmOverflow::filter);
            }
        }
    }
    std::copy_n(input.end() - history * channels, history * channels, samples_.begin());
    return output;
}

std::vector<float> AjocQmf::push(std::span<const float> input, AjocFrame frame) {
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
