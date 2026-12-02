// SPDX-License-Identifier: BSD-3-Clause
// The quality metric of opus_compare, the comparison tool of the Opus decoder
// conformance tests (RFC 6716 section 6, updated by RFC 8251), from
// src/opus_compare.c of the pinned libopus 1.5.2, for 48 kHz signals of equal
// length compared in memory. The computation follows the original step by
// step; reading files, the mono downmix of the reference and the lower
// output rates are left out.
//
// Copyright (c) 2011-2012 Xiph.Org Foundation, Mozilla Corporation
// Written by Jean-Marc Valin and Timothy B. Terriberry
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions
// are met:
//
// - Redistributions of source code must retain the above copyright
// notice, this list of conditions and the following disclaimer.
//
// - Redistributions in binary form must reproduce the above copyright
// notice, this list of conditions and the following disclaimer in the
// documentation and/or other materials provided with the distribution.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
// OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
// PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
// LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
// NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
// SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace opus_compare {

constexpr int nbands = 21, nfreqs = 240, window_size = 480, window_step = 120;
// Bark-derived CELT bands on which the pseudo-NMR is computed.
constexpr int bands[nbands + 1]{0, 2, 4, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32, 40, 48, 56, 68, 80, 96, 120, 156, 200};

// Samples as 16-bit values, the format the tool reads: float PCM in [-1, 1)
// scaled by 32768, rounded and clipped.
inline std::vector<float> pcm16(const std::vector<float>& in) {
    std::vector<float> out(in.size());
    for (std::size_t i = 0; i < in.size(); ++i)
        out[i] = std::clamp(std::nearbyint(in[i] * 32768.0f), -32768.0f, 32767.0f);
    return out;
}

inline void band_energy(float* out, float* ps, const float* in, int channels, std::size_t frames) {
    constexpr float pi = 3.14159265F;
    std::vector<float> window(window_size), c(window_size), s(window_size), x(std::size_t(channels) * window_size);
    constexpr int ps_size = window_size / 2;
    for (int j = 0; j < window_size; ++j) window[j] = 0.5F - 0.5F * float(std::cos((2 * pi / (window_size - 1)) * j));
    for (int j = 0; j < window_size; ++j) c[j] = float(std::cos((2 * pi / window_size) * j));
    for (int j = 0; j < window_size; ++j) s[j] = float(std::sin((2 * pi / window_size) * j));
    for (std::size_t i = 0; i < frames; ++i) {
        for (int ch = 0; ch < channels; ++ch)
            for (int k = 0; k < window_size; ++k)
                x[ch * window_size + k] = window[k] * in[(i * window_step + k) * channels + ch];
        int j = 0;
        for (int b = 0; b < nbands; ++b) {
            float p[2]{0, 0};
            for (; j < bands[b + 1]; ++j)
                for (int ch = 0; ch < channels; ++ch) {
                    float re = 0, im = 0;
                    int t = 0;
                    for (int k = 0; k < window_size; ++k) {
                        re += c[t] * x[ch * window_size + k];
                        im -= s[t] * x[ch * window_size + k];
                        t += j;
                        if (t >= window_size) t -= window_size;
                    }
                    ps[(i * ps_size + j) * channels + ch] = re * re + im * im + 100000;
                    p[ch] += ps[(i * ps_size + j) * channels + ch];
                }
            if (out) {
                out[(i * nbands + b) * channels] = p[0] / float(bands[b + 1] - bands[b]);
                if (channels == 2) out[(i * nbands + b) * channels + 1] = p[1] / float(bands[b + 1] - bands[b]);
            }
        }
    }
}

// The internal weighted error of `tested` (the decoder under test) against
// `reference`, both interleaved 16-bit values of `channels` (1 or 2) channels.
inline double weighted_error(const std::vector<float>& reference, const std::vector<float>& tested, int channels) {
    if (channels < 1 || channels > 2 || reference.size() != tested.size() || reference.size() % channels)
        throw std::invalid_argument("opus_compare: signals of equal length and one or two channels");
    const std::size_t length = reference.size() / channels;
    if (length < window_size) throw std::invalid_argument("opus_compare: insufficient sample data");
    const std::size_t frames = (length - window_size + window_step) / window_step;
    std::vector<float> xb(frames * nbands * channels), X(frames * nfreqs * channels), Y(frames * nfreqs * channels);
    band_energy(xb.data(), X.data(), reference.data(), channels, frames);
    band_energy(nullptr, Y.data(), tested.data(), channels, frames);
    for (std::size_t i = 0; i < frames; ++i) {
        // Frequency masking (low to high): 10 dB/Bark slope.
        for (int b = 1; b < nbands; ++b)
            for (int ch = 0; ch < channels; ++ch)
                xb[(i * nbands + b) * channels + ch] += 0.1F * xb[(i * nbands + b - 1) * channels + ch];
        // Frequency masking (high to low): 15 dB/Bark slope.
        for (int b = nbands - 1; b-- > 0;)
            for (int ch = 0; ch < channels; ++ch)
                xb[(i * nbands + b) * channels + ch] += 0.03F * xb[(i * nbands + b + 1) * channels + ch];
        // Temporal masking: -3 dB/2.5ms slope.
        if (i > 0)
            for (int b = 0; b < nbands; ++b)
                for (int ch = 0; ch < channels; ++ch)
                    xb[(i * nbands + b) * channels + ch] += 0.5F * xb[((i - 1) * nbands + b) * channels + ch];
        // Allowing some cross-talk.
        if (channels == 2)
            for (int b = 0; b < nbands; ++b) {
                const float l = xb[(i * nbands + b) * channels], r = xb[(i * nbands + b) * channels + 1];
                xb[(i * nbands + b) * channels] += 0.01F * r;
                xb[(i * nbands + b) * channels + 1] += 0.01F * l;
            }
        // Apply masking.
        for (int b = 0; b < nbands; ++b)
            for (int j = bands[b]; j < bands[b + 1]; ++j)
                for (int ch = 0; ch < channels; ++ch) {
                    X[(i * nfreqs + j) * channels + ch] += 0.1F * xb[(i * nbands + b) * channels + ch];
                    Y[(i * nfreqs + j) * channels + ch] += 0.1F * xb[(i * nbands + b) * channels + ch];
                }
    }
    // Average of consecutive frames to make comparison slightly less sensitive.
    for (int b = 0; b < nbands; ++b)
        for (int j = bands[b]; j < bands[b + 1]; ++j)
            for (int ch = 0; ch < channels; ++ch) {
                float xtmp = X[j * channels + ch], ytmp = Y[j * channels + ch];
                for (std::size_t i = 1; i < frames; ++i) {
                    const float xtmp2 = X[(i * nfreqs + j) * channels + ch], ytmp2 = Y[(i * nfreqs + j) * channels + ch];
                    X[(i * nfreqs + j) * channels + ch] += xtmp;
                    Y[(i * nfreqs + j) * channels + ch] += ytmp;
                    xtmp = xtmp2;
                    ytmp = ytmp2;
                }
            }
    double err = 0;
    for (std::size_t i = 0; i < frames; ++i) {
        double ef = 0;
        for (int b = 0; b < nbands; ++b) {
            double eb = 0;
            for (int j = bands[b]; j < bands[b + 1]; ++j)
                for (int ch = 0; ch < channels; ++ch) {
                    const float re = Y[(i * nfreqs + j) * channels + ch] / X[(i * nfreqs + j) * channels + ch];
                    float im = re - float(std::log(re)) - 1;
                    // Less sensitive around the SILK/CELT cross-over, for mode freedom in the filters.
                    if (j >= 79 && j <= 81) im *= 0.1F;
                    if (j == 80) im *= 0.1F;
                    eb += im;
                }
            eb /= (bands[b + 1] - bands[b]) * channels;
            ef += eb * eb;
        }
        ef /= nbands;
        ef *= ef;
        err += ef * ef;
    }
    return std::pow(err / double(frames), 1.0 / 16);
}

// The Opus quality metric in percent; the tested signal passes at 0 or above.
inline double quality(double weighted_error) { return 100 * (1 - 0.5 * std::log(1 + weighted_error) / std::log(1.13)); }

// The quality of the first `count` interleaved values of float PCM, as the
// tool sees the same signals written to 16-bit files.
inline double quality(const std::vector<float>& reference, const std::vector<float>& tested, std::size_t count,
                      int channels) {
    if (count > reference.size() || count > tested.size()) throw std::invalid_argument("opus_compare: count");
    const std::vector<float> x(reference.begin(), reference.begin() + static_cast<std::ptrdiff_t>(count));
    const std::vector<float> y(tested.begin(), tested.begin() + static_cast<std::ptrdiff_t>(count));
    return quality(weighted_error(pcm16(x), pcm16(y), channels));
}

} // namespace opus_compare
