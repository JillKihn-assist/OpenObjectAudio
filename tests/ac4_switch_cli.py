# SPDX-License-Identifier: Apache-2.0
"""AC-4 SIMPLE block switching checked on an absolute PCM time axis."""
from functools import lru_cache
from fractions import Fraction
from itertools import accumulate
import math
import struct
import sys
import unittest

import ac4_mono_cli as mono
from ac4_mp4 import bits, movie
from ac4_rate_cli import filtered_at, packet
from ac4_stereo_cli import frame as stereo_frame

FULL = 2048

# TS 103 190-1 tables 37, 38, 100, 106 and 109. Each fixture pairs the
# transmitted sf_info with window groups in time order. Each row within a
# group gives the signed pulses in the first one or two four-line bands.
LONG = ([(1, 1), (2, 6)], [(2048, [(1, -1)])])
UP = ([(0, 1), (2, 2), (3, 2), (2, 6), (1, 6), (1, 1)],
      [(512, [(1, 1), (-1, 1)]), (1024, [(-1,)])])
DOWN = ([(0, 1), (3, 2), (1, 2), (1, 6), (2, 5), (0b101, 3)],
        [(1024, [(1,)]), (256, [(-1, -1), (1, 1)]), (256, [(1, -1), (-1, 1)])])
# Equal lengths allow the second group to cross the middle of the frame.
ACROSS = ([(0, 1), (2, 2), (2, 2), (2, 6), (0b011, 3)],
          [(512, [(-1, 1)]), (512, [(1, 1), (-1, -1), (1, -1)])])
SHORT = ([(0, 1), (0, 2), (0, 2), (2, 4), (0x7fff, 15)],
         [(128, [(1, -1), (1, 1), (-1, 1), (-1, -1)] * 4)])


def spectral(layout, track):
    # Tables 39–41 and §5.1.5. Book 1, one section per group. The two
    # tracks excite bins (3, 5) and (1, 7) respectively, with gains 8 and 4.
    words = ({-1: 0b01011, 1: 0b01100}, {-1: 0b01001, 1: 0b01110})
    sections, symbols, scales = [], [], []
    for n, windows in layout[1]:
        bands = len(windows[0])
        sections += [(1, 4), (bands - 1, 3 if n <= 512 else 5)]
        for band in range(bands):
            book = words[track ^ band]
            symbols += [(book[row[band]], 5) for row in windows]
            scales.append((1, 1) if scales else (112 - 4 * track, 8))
    return sections + symbols + scales + [(0, 1)]


def single(seq, layout):
    audio = bits([(0, 2)] + layout[0] + spectral(layout, 0))
    payload = struct.pack('>H', len(audio) << 1) + audio + b'\xb8\x01\x00'
    toc = bits([(0, 2), (seq, 10), (0, 1), (1, 1), (13, 4), (1, 1), (1, 1), (0, 1),
                (1, 1), (0, 15), (0, 1), (0, 3), (1, 1), (0, 4), (1, 2), (1, 1), (len(payload), 11)])
    return b'\xac\x40' + struct.pack('>H', len(toc) + len(payload)) + toc + payload


def pair(seq, left, right, sap):
    if sap is None:
        info = [(0, 1), (0, 1)] + left[0] + [(0, 1)] + right[0]
    else:
        info = [(1, 1)] + left[0] + [(sap, 2)]
    audio = bits([(0, 2)] + info + spectral(left, 0) + spectral(right, 1))
    return stereo_frame(seq, audio)


@lru_cache(None)
def kbd(n):
    # Table 186. Integrate I0 at midpoints, cancelling common constants.
    alpha = {2048: 3, 1920: 3, 1536: 3, 1024: 4, 960: 4, 768: 4,
             512: 4.5, 384: 4.5, 256: 5, 128: 6, 96: 6}[n]
    nodes = [math.cos(math.pi * (i + .5) / 48) for i in range(48)]
    kernel = []
    for i in range(n + 1):
        x = alpha * math.pi * math.sqrt(1 - (2 * i / n - 1)**2)
        kernel.append(math.fsum(math.exp(x * c) for c in nodes))
    total = math.fsum(kernel)
    return [math.sqrt(v / total) for v in accumulate(kernel[:-1])]


def rise(n, neighbor):
    width = min(n, neighbor)
    pad = (n - width) // 2
    return [0.] * pad + kbd(width) + [1.] * pad


def blocks(layout, channel=0, ms=False):
    for n, windows in layout[1]:
        for row in windows:
            x = [(k, 8 * sign) for k, sign in zip((3, 5), row)]
            y = [(k, 4 * sign) for k, sign in zip((1, 7), row)]
            if ms:
                yield n, x + [(k, -v if channel else v) for k, v in y]
            else:
                yield n, y if channel else x


def reference(sequence, full=FULL):
    # §5.5.2. Each half-window is centered in the full overlap interval.
    # Place all cosine sums on one timeline, using both neighboring lengths
    # directly. Only samples belonging to the supplied frames are emitted.
    lengths = [full] + [n for n, _ in sequence] + [full]
    pcm = [0.] * sum(lengths[1:-1])
    cursor = 0
    for i, (n, spectrum) in enumerate(sequence, 1):
        start = cursor + (full - n) // 2
        window = rise(n, lengths[i-1]) + rise(n, lengths[i+1])[::-1]
        for t, gain in enumerate(window):
            if start + t >= len(pcm):
                break
            phase = math.pi / n * (t + .5 + n / 2)
            pcm[start + t] += gain / n * math.fsum(v * math.cos(phase * (k + .5)) for k, v in spectrum)
        cursor += n
    return pcm


class Switching(unittest.TestCase):
    run_file = mono.Mono.run_file

    def check(self, packets, channels):
        raw = b''.join(packets)
        summary, pcm = self.run_file(raw)
        frames = FULL * len(packets)
        self.assertEqual((summary['frames'], summary['channels'], summary['stage']), (frames, len(channels), 'imdct'))
        samples = struct.unpack(f'<{frames * len(channels)}f', pcm)
        for ch, sequence in enumerate(channels):
            expected = reference(sequence)
            self.assertEqual(len(expected), frames)
            for i, (actual, target) in enumerate(zip(samples[ch::len(channels)], expected)):
                self.assertAlmostEqual(actual, target, delta=2e-8, msg=f'channel {ch}, sample {i}')
        _, tail = self.run_file(raw, '--preroll', '2')
        self.assertEqual(tail, pcm[2 * FULL * len(channels) * 4:])
        return pcm

    def test_mono(self):
        layouts = [LONG, DOWN, UP, ACROSS, SHORT, LONG]
        packets = [single(i, layout) for i, layout in enumerate(layouts, 1)]
        pcm = self.check(packets, [[block for layout in layouts for block in blocks(layout)]])
        # A 512-sample start after a 128-sample tail exposes both stale
        # overlap and a stale previous length at the splice.
        restart = (UP, LONG, DOWN)
        fresh = [single(i, layout) for i, layout in enumerate(restart)]
        after = self.check(fresh, [[b for layout in restart for b in blocks(layout)]])
        self.assertEqual(self.run_file(b''.join(packets[:-1] + fresh))[1], pcm[:-4 * FULL] + after)

    def test_stereo(self):
        # Independent headers use distinct block clocks. Shared headers use
        # the same groups for both tracks, with direct or M/S processing.
        layouts = [(LONG, SHORT, None), (DOWN, UP, None), (ACROSS, ACROSS, 2),
                   (UP, UP, 0), (SHORT, SHORT, 2), (LONG, DOWN, None), (LONG, LONG, 0)]
        packets = [pair(i, *row) for i, row in enumerate(layouts, 1)]
        channels = [[block for row in layouts for block in blocks(row[ch], ch, row[2] == 2)] for ch in (0, 1)]
        self.check(packets, channels)

    def test_fractional_clock(self):
        # 30000/1001 fps. The FIR looks into the next frame across nine
        # differently sized windows and a sequence-counter wrap.
        full = (LONG[0], [(1536, [(1, -1)])])
        rising = (UP[0], [(384, [(1, 1), (-1, 1)]), (768, [(-1,)])])
        falling = ([(0, 1), (3, 2), (0, 2), (1, 6), (2, 4), (127, 7)],
                   [(768, [(1,)]), (96, [(1, -1), (-1, 1)] * 4)])
        layouts = [full, rising, falling, rising, full]
        packets = [packet(3, seq, False, bits([(0, 2)] + layout[0] + spectral(layout, 0)))
                   for seq, layout in zip((1020, 1, 2, 3, 4), layouts)]
        summary, pcm = self.run_file(b''.join(packets))
        self.assertEqual(summary['frames'], 8008)
        samples = struct.unpack('<8008f', pcm)
        signal = reference([b for layout in layouts for b in blocks(layout)], 1536)
        for m in range(0, len(samples), 13):
            t = float(Fraction(960 * m, 1001))
            expected = filtered_at(signal, t, 48000 * 960 / 1001)
            self.assertAlmostEqual(samples[m], expected, delta=5e-8, msg=f'sample {m}')
        dsi = bits([(0, 10), (1, 1), (3, 4), (1, 9), (1, 1), (0, 42)])
        for start in (None, 1 << 35):
            data, _ = movie([p[4:] for p in packets], [8008] * 5, scale=240000, dsi=dsi, start=start)
            _, tail = self.run_file(data, '--coded-stream', '1', '--preroll', '2')
            self.assertEqual(tail, pcm[4 * 3203:])


if __name__ == '__main__':
    mono.TOOL = sys.argv.pop(1)
    unittest.main()
