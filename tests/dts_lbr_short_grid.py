# SPDX-License-Identifier: Apache-2.0
"""DTS Express four-band residuals and their equal-frequency eight-band projections."""
import argparse
from array import array
from math import cos, pi, sin, sqrt
import subprocess
import sys

from dts_express import run, wrap
from fixtures.dts_lbr_residual import chunk, le


RATES = {32000: 2, 44100: 6, 48000: 12}
# Position, sign and distinct scale for each channel's bands 2 and 3.
PULSES = (((40, 1, 46), (81, -1, 44)), ((54, -1, 43), (98, 1, 45)))
SILENCE = '1' + '0' * 128
GRID2 = '0' * 8


def envelope(scale):
    return '0011111011' + le(5, 3) + le(scale, 6) + '0001' * 7


def pulse(channel, band):
    pos, sign, _ = PULSES[channel][band - 2]
    return '1' + '0' * pos + ('11' if sign > 0 else '10') + '0' * (127 - pos)


def layers(rate, channels, bands, avg='11'):
    # Tables 9-22..27. At 32 kHz both channels of bands 2 and 3 are in
    # TS1. At 44.1/48 kHz the second pass carries the independent right.
    split = 4000 * 32 // rate if channels == 2 else 2
    mask = '0' * 8 if channels == 2 else ''
    primary = PULSES if split == 4 else PULSES[:1]
    grid = ''.join(envelope(scale) for pair in zip(*primary) for _, _, scale in pair)
    upper = envelope(46) * 2 + '11' * 4 if bands == 8 else ''
    grid += upper if bands == 8 else avg
    # Profile 0x90 selects variable-length three-level coding throughout.
    high = le(0x90, 8) + le(8, 4) * (32 * channels)
    high += (mask + SILENCE * channels) * 2 + envelope(46) * (2 * channels) + '0' * 16
    first = le(8, 4) * (8 * channels)
    for b in (2, 3):
        first += mask + pulse(0, b)
        if b < split:
            first += pulse(1, b)
    first += GRID2
    second = ''
    if bands == 8:
        # Four extra bands carry actual zero symbols and neutral Grid3.
        zero = '1' * 8 + mask + SILENCE
        first += zero * 2
        second = le(6, 3) + zero + le(7, 3) + zero
    if channels == 2 and split < bands:
        second += ''.join(envelope(scale) for _, _, scale in PULSES[1][split - 2:]) + upper + GRID2
        for b in range(split, bands):
            second += mask + pulse(1, b) if b < 4 else '1' * 8 + mask + SILENCE
        second += '0' * 24  # SecChPres lookahead
    return grid, high, first, second


def stream(rate, channels, bands, parts):
    payload = b''.join(chunk(k, bits) for k, bits in zip((48, 64, 80, 96), parts) if bits)
    return wrap(payload, groups=channels, sample_code=RATES[rate], flags=0x18 if bands == 4 else 0x10) * 2


def window(t, size):
    u = sin(pi * (t + 0.5) / size) ** 2
    return sqrt(u ** 3 * (10 - 15 * u + 6 * u ** 2))


def reference(pulses, bands):
    # Direct short MDCT and long IMDCT sums, independent of the decoder's
    # DCT-IV folding. Each impulse contributes to two overlapping windows.
    pcm = [0.] * 4096
    for b, (pos, sign, scale) in enumerate(pulses, 2):
        gain = 0.645 * 2 ** (scale / 2 - 1.75) * 2 ** -25 * 2 / sqrt(bands)
        for step in (pos // 4, pos // 4 + 1):
            t = pos - 4 * step + 4
            mdct = [cos(pi / 4 * (t + 2.5) * (k + 0.5)) for k in range(4)]
            for i in range(256):
                value = sum(x * cos(pi / 128 * (i + 64.5) * (4 * b + k + 0.5)) for k, x in enumerate(mdct))
                pcm[128 * step + i] += sign * gain * window(t, 8) * window(i, 256) * value
    return pcm * 2


def compare(raw, expected, minimum_db):
    actual = array('f', raw)
    if sys.byteorder == 'big':
        actual.byteswap()
    assert len(actual) == len(expected) * len(expected[0])
    for channel, plane in enumerate(expected):
        error = sum((x - y) ** 2 for x, y in zip(actual[channel::len(expected)], plane))
        power = sum(y * y for y in plane)
        assert power > 0 and error <= power * 10 ** (-minimum_db / 10), (channel, error, power)


def projections(tool, ffmpeg):
    for bands in (4, 8):
        planes = [reference(pulses, bands) for pulses in PULSES]
        averages = ('11', '') if bands == 4 else ('11',)
        for rate in RATES:
            for channels in (1, 2):
                for avg in averages:
                    data = stream(rate, channels, bands, layers(rate, channels, bands, avg))
                    info, raw = run(tool, data)
                    assert info['frames'] == 8192 and info['sample_rate'] == rate and info['channels'] == channels
                    assert not info['fallback_units']
                    compare(raw, planes[:channels], 110)
                    if ffmpeg and bands == 8:
                        external = subprocess.check_output([ffmpeg, '-v', 'error', '-xerror', '-nostdin',
                                                            '-f', 'dts', '-i', '-', '-f', 'f32le', '-'], input=data)
                        compare(external, planes[:channels], 40)


def boundaries(tool):
    grid, high, first, second = layers(48000, 2, 4)
    # Without TS2 the primary drives both outputs.
    shared = stream(48000, 2, 4, (grid, high, first, ''))
    left = reference(PULSES[0], 4)
    compare(run(tool, shared)[1], [left] * 2, 110)
    # A scaled TS2 can end mid-band. R2 is complete, R3 uses L3.
    partial = stream(48000, 2, 4, (grid, high, first, second[:-128]))
    compare(run(tool, partial)[1], [left, reference((PULSES[1][0], PULSES[0][1]), 4)], 110)
    # The same 26 bits can encode either neutral stereo with avgG3 or
    # a non-neutral left minimum when the average is absent.
    ambiguous = grid + '0' * 8 + '01' * 8
    right_grid = 2 * len(envelope(46))
    non_neutral = second[:right_grid] + '1' + second[right_grid + 1:]
    for bad in ((ambiguous, high, first, ''), (grid[:-2] + '10', high, first, second),
                (grid[:-16], high, first, second), (grid, high, first[:-24], second),
                (grid, high, first[:-8], second), (grid, high, first[:-1] + '1', second),
                (grid, high, first + '1', second), (grid, high, first, non_neutral),
                (grid, high, first, second + '1')):
        run(tool, stream(48000, 2, 4, bad), reject=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('ooa_streams')
    parser.add_argument('--ffmpeg')
    args = parser.parse_args()
    projections(args.ooa_streams, args.ffmpeg)
    boundaries(args.ooa_streams)
