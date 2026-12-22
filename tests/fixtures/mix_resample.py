# SPDX-License-Identifier: Apache-2.0
"""Offline reference for ExSS mixing within each sample-rate family.

Interpolation inserts zeros and divides each output by its phase gain.
Decimation filters at the higher rate and keeps every Rth sample for
ratio R. The programme is filtered at once, with silence before the
first and after the last sample, independently of the decoder's buffering.
"""
from itertools import combinations
from math import pi, sin, sqrt
from operator import mul


# Radius in low-rate samples, Kaiser beta and cutoff relative to the
# lower rate. Each family has a fixed fractional transition band.
_BANDS = {
    pair: spec
    for family, spec in (((8000, 16000, 32000, 64000, 128000), (40, 10.06, 11 / 24)),
                         ((11025, 22050, 44100, 88200, 176400), (72, 10.5, 21025 / 44100)),
                         ((12000, 24000, 48000, 96000, 192000), (40, 10.06, 11 / 24)))
    for pair in combinations(family, 2)
}


def _i0(x):
    total, term, k = 1.0, 1.0, 0
    while term > 1e-17 * total:
        k += 1
        term *= (x / (2 * k)) ** 2
        total += term
    return total


def prototype(low, high):
    radius, beta, edge = _BANDS[low, high]
    ratio = high // low
    half, cutoff = radius * ratio, edge / ratio

    def tap(n):
        x = 2 * cutoff * n
        sinc = sin(pi * x) / (pi * x) if n else 1.0
        return 2 * cutoff * sinc * _i0(beta * sqrt(1 - (n / half) ** 2)) / _i0(beta)
    taps = [tap(n) for n in range(-half, half + 1)]
    total = sum(taps)
    return [t / total for t in taps]


def _filter(signal, taps, stride=1):
    """Centred convolution evaluated at the retained output positions."""
    pad = [0.0] * (len(taps) // 2)
    padded = pad + signal + pad
    kernel = taps[::-1]
    return [sum(map(mul, kernel, padded[n:n + len(kernel)]))
            for n in range(0, len(signal) - stride + 1, stride)]


def resample(frames, input_rate, output_rate):
    """Convert interleaved frame tuples in one FIR pass, even at 16:1."""
    low, high = sorted((input_rate, output_rate))
    ratio = high // low
    taps = prototype(low, high)
    channels = list(zip(*frames))
    if input_rate > output_rate:
        result = [_filter(list(ch), taps, ratio) for ch in channels]
    else:
        # The filter centre is on phase zero. Each phase sums to one.
        gains = [sum(taps[p::ratio]) for p in range(ratio)]
        result = []
        for ch in channels:
            stuffed = [0.0] * (ratio * len(ch))
            stuffed[::ratio] = ch
            result.append([v / gains[n % ratio] for n, v in enumerate(_filter(stuffed, taps))])
    return list(zip(*result))
