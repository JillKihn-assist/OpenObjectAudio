# SPDX-License-Identifier: Apache-2.0
"""Offline reference for the two ExSS mix clock families.

Each Kaiser-windowed sinc has its cutoff halfway between 20 kHz and
the lower rate's Nyquist frequency. Interpolation
inserts zeros and divides each output by the gain of its own phase.
Decimation filters at the higher rate and keeps the even samples. The whole
programme is filtered at once, with silence before the first and after the
last sample, so it shares no state or buffering with the decoder.
"""
from math import pi, sin, sqrt


def _i0(x):
    total, term, k = 1.0, 1.0, 0
    while term > 1e-17 * total:
        k += 1
        term *= (x / (2 * k)) ** 2
        total += term
    return total


def prototype(low, high):
    half, beta = {(44100, 88200): (144, 10.5), (48000, 96000): (80, 10.06)}[low, high]
    cutoff = (20000 + low / 2) / (2 * high)

    def tap(n):
        x = 2 * cutoff * n
        sinc = sin(pi * x) / (pi * x) if n else 1.0
        return 2 * cutoff * sinc * _i0(beta * sqrt(1 - (n / half) ** 2)) / _i0(beta)
    taps = [tap(n) for n in range(-half, half + 1)]
    total = sum(taps)
    return [t / total for t in taps]


def _filter(signal, taps):
    """Full-band convolution centred on each sample, zero outside the signal."""
    size = len(signal)
    half = len(taps) // 2
    return [sum(taps[j + half] * signal[n - j] for j in range(-half, half + 1) if 0 <= n - j < size)
            for n in range(size)]


def resample(frames, input_rate, output_rate):
    """Convert interleaved frame tuples at a ratio of 2:1 or 1:2."""
    taps = prototype(*sorted((input_rate, output_rate)))
    channels = list(zip(*frames))
    if input_rate > output_rate:
        result = [_filter(list(ch), taps)[::2] for ch in channels]
    else:
        # Output 2m + p sees taps of parity p. Each phase sums to one.
        gains = [sum(taps[p::2]) for p in (0, 1)]
        result = []
        for ch in channels:
            stuffed = [0.0] * (2 * len(ch))
            stuffed[::2] = ch
            result.append([v / gains[n % 2] for n, v in enumerate(_filter(stuffed, taps))])
    return list(zip(*result))
