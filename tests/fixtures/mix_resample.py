# SPDX-License-Identifier: Apache-2.0
"""Offline references for ExSS mixing within each sample-rate family and between 44.1 and 48 kHz.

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


def cross_clock(frames, input_rate, output_rate, positions):
    """Evaluate 44.1 <-> 48 kHz conversion of interleaved frames at absolute output positions.

    Each output reads the inputs within 72 periods of 44.1 kHz of its instant,
    weighted by a Kaiser-windowed sinc with a 21,025 Hz cutoff in seconds, and is
    divided by the sum of those weights. Instants are compared on the 7,056 kHz
    clock, so the window edges match the decoder exactly.
    """
    common = 7056000
    in_tick, out_tick, edge = common // input_rate, common // output_rate, 72 * 160
    beta, scale = 10.5, _i0(10.5)
    result = []
    for n in positions:
        centre = n * out_tick
        acc = [0.0] * len(frames[0])
        total = 0.0
        for m in range(-((edge - centre) // in_tick), (centre + edge) // in_tick + 1):
            ticks = centre - m * in_tick
            if abs(ticks) > edge:
                continue
            x = 2 * 21025 * ticks / common
            weight = (sin(pi * x) / (pi * x) if ticks else 1.0) * _i0(beta * sqrt(1 - (ticks / edge) ** 2)) / scale
            total += weight
            if 0 <= m < len(frames):
                acc = [a + weight * v for a, v in zip(acc, frames[m])]
        result.append(tuple(a / total for a in acc))
    return result
