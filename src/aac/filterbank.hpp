// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "windows.hpp"
#include "../audio_math.hpp"

#include <kiss_fft.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <memory>
#include <new>
#include <numbers>
#include <span>
#include <type_traits>

namespace ooa::aac {

// AAC-LC and MPEG-H FD share the 1024/128 synthesis filter bank.
// One decoder can reuse both FFT plans and work buffers across channels.
class Filterbank {
    static_assert(std::is_same_v<kiss_fft_scalar, double>);

    struct FreePlan {
        void operator()(kiss_fft_cfg plan) const noexcept { kiss_fft_free(plan); }
    };

    template<unsigned length>
    struct Imdct {
        using Window = std::array<kiss_fft_cpx, 2 * length>;
        static constexpr double step = std::numbers::pi / length;
        static constexpr double shift = (length + 1) * .5;
        std::unique_ptr<kiss_fft_state, FreePlan> plan{kiss_fft_alloc(2 * length, 1, nullptr, nullptr)};
        std::array<kiss_fft_cpx, length> pre;
        Window input{}, output{};

        Imdct() {
            if (!plan) throw std::bad_alloc();
            // IMDCT phase = pi/N * (t + shift) * (k + 1/2). The inverse
            // FFT supplies the t*k term, unscaled.
            for (unsigned k = 0; k < length; ++k) {
                const double phase = step * shift * k;
                pre[k] = {std::cos(phase), std::sin(phase)};
            }
        }

        // Fold the two window slopes and PCM normalization into the final
        // rotation. A 128-sample slope on a long transform is centred between
        // 448 zeros and 448 ones (reversed on the second half).
        template<unsigned slope = length>
        static auto make_windows() {
            std::array<Window, 2> weights;
            // ISO/IEC 23003-3 §7.9.3.2.
            const auto& rise = kbd_rise<slope, slope == short_bins ? 6 : 4>();
            for (unsigned t = 0; t < 2 * length; ++t) {
                const double phase = step * .5 * (t + shift);
                const auto distance = std::min(t, 2 * length - 1 - t);
                constexpr unsigned pad = (length - slope) / 2;
                const double position = slope == length ? t + .5
                    : std::clamp(distance + .5 - pad, 0., double(slope));
                const double sine = std::sin(std::numbers::pi / slope * .5 * position);
                const double kbd = distance < pad ? 0 : distance >= pad + slope ? 1 : rise[distance - pad];
                const auto rotate = [phase](double gain) {
                    gain /= 32768 * length;
                    return kiss_fft_cpx{gain * std::cos(phase), gain * std::sin(phase)};
                };
                weights[0][t] = rotate(sine);
                weights[1][t] = rotate(kbd);
            }
            return weights;
        }

        void add(std::span<const double> bins, std::span<double> block,
                 const Window& left, const Window& right) noexcept {
            for (unsigned k = 0; k < length; ++k) {
                const double x = bins[k];
                input[k] = {pre[k].r * x, pre[k].i * x};
            }
            kiss_fft(plan.get(), input.data(), output.data());
            for (unsigned t = 0; t < 2 * length; ++t) {
                const auto weight = (t < length ? left : right)[t];
                block[t] += weight.r * output[t].r - weight.i * output[t].i;
            }
        }
    };

    Imdct<long_bins> long_fft;
    Imdct<short_bins> short_fft;

public:
    // Dequantized lines use gain 2^((sf-100)/4). The cosine sum for
    // N bins is divided by N and by 32768 for normalized float PCM.
    // Each channel supplies its previous and current shape and overlap.
    // pcm starts at this channel's first sample and advances by stride.
    void synthesize(const Spectrum& spectrum, Sequence sequence, bool head, bool tail,
                    Spectrum& overlap, std::span<float> pcm, std::size_t stride = 1) noexcept {
        constexpr unsigned n = long_bins;
        constexpr unsigned flank = (n - short_bins) / 2;
        std::array<double, 2 * n> block{};
        if (sequence == Sequence::eight_short) {
            static const auto windows = Imdct<short_bins>::make_windows();
            for (unsigned base = 0; base < n; base += short_bins) {
                short_fft.add(std::span(spectrum).subspan(base, short_bins),
                              std::span(block).subspan(flank + base, 2 * short_bins),
                              windows[base ? tail : head], windows[tail]);
            }
        } else {
            static const auto windows = Imdct<n>::make_windows();
            static const auto transition = Imdct<n>::make_windows<short_bins>();
            long_fft.add(spectrum, block, (short_head(sequence) ? transition : windows)[head],
                         (short_tail(sequence) ? transition : windows)[tail]);
        }
        for (unsigned t = 0; t < n; ++t) {
            pcm[stride * t] = static_cast<float>(block[t] + overlap[t]);
            overlap[t] = block[n + t];
        }
    }
};

} // namespace ooa::aac
