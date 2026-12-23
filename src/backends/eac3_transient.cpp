// SPDX-License-Identifier: Apache-2.0
#include "eac3_transient.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace ooa::eac3 {
namespace {

constexpr int fade_in = 256, fade_out = 128;

// Constant-amplitude crossfade with a half Hann taper, including both endpoints.
template<int N>
float rise(int sample) noexcept {
    static const auto weights = [] {
        std::array<float, N> w;
        for (int i = 0; i < N; ++i)
            w[static_cast<std::size_t>(i)] = static_cast<float>(.5 - .5 * std::cos(std::numbers::pi * i / (N - 1)));
        return w;
    }();
    return weights[static_cast<std::size_t>(sample)];
}

} // namespace

bool Transient::process(std::span<float> pcm, std::optional<TransientInfo> event) noexcept {
    if (event) {
        // §E.1.3.2.22 gives a frame-relative offset in four-sample units.
        // Pulse measurements place the programme origin 256 samples into
        // our untrimmed IMDCT output. The same offset holds across frames.
        const int end = 256 + static_cast<int>(event->location) * 4;
        // §E.2.7.2, Fig. E.2.2. Pre-noise begins at the leading edge
        // of the coding block before the one containing the transient.
        const int pn = 256 + end % 256;
        const int begin = end - (pn + fade_in + static_cast<int>(event->length));
        const int source = end - 2 * (fade_in + pn);
        if (begin < 0 || source < -available_) return false;
        for (std::size_t k = 0; k < count_; ++k) {
            const auto& other = pending_[k];
            if (source < other.end && other.begin - other.lag < end) return false;
        }
        pending_[count_++] = {begin, end, begin - source};
    }

    const int size = static_cast<int>(pcm.size());
    const int capacity = static_cast<int>(history_.size());
    decltype(history_) previous;
    if (count_) previous = history_;
    if (size < capacity)
        std::memmove(history_.data(), history_.data() + size, (history_.size() - pcm.size()) * sizeof(float));
    const auto keep = std::min(history_.size(), pcm.size());
    std::copy_n(pcm.data() + pcm.size() - keep, keep, history_.data() + history_.size() - keep);
    available_ = std::min(capacity, available_ + size);

    auto* samples = pcm.data();
    std::size_t remaining = 0;
    for (std::size_t k = 0; k < count_; ++k) {
        const auto [begin, end, lag] = pending_[k];
        // Reverse order preserves all source samples in an overlapping copy.
        for (int i = std::min(end, size) - 1; i >= std::max(begin, 0); --i) {
            const int from = i - lag;
            const float replacement = from < 0 ? previous.data()[capacity + from] : samples[from];
            if (i < begin + fade_in)
                samples[i] = std::lerp(samples[i], replacement, rise<fade_in>(i - begin));
            else if (i >= end - fade_out)
                samples[i] = std::lerp(replacement, samples[i], rise<fade_out>(i - end + fade_out));
            else
                samples[i] = replacement;
        }
        if (end > size)
            pending_[remaining++] = {begin - size, end - size, lag};
        else
            // A later event may only use untouched history.
            available_ = std::min(available_, size - end);
    }
    count_ = remaining;
    return true;
}

} // namespace ooa::eac3
