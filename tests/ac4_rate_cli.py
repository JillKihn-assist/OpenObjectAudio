# SPDX-License-Identifier: Apache-2.0
"""AC-4 transform lengths, splices and output sample clocks."""
from fractions import Fraction
import math
import struct
import sys
import unittest

import ac4_mono_cli as mono
from ac4_mp4 import bits, movie


# Table 83. Durations in 1/240000 second units also cover fractional AUs.
LENGTHS = (1920, 1920, 2048, 1536, 1536, 960, 960, 1024, 768, 768, 512, 384, 384)
TICKS = (10010, 10000, 9600, 8008, 8000, 5005, 5000, 4800, 4004, 4000, 2400, 2002, 2000)


def coded_frame(index, seq, stereo, metadata=b'\xb8\x01\x00'):
    # One full block. Two distinct tones in the first spectral band.
    n = LENGTHS[index]
    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    sec = [(1, 4), (0, 5 if n >= 768 else 3)]
    shared = [(0, 2), (1, 1), transform, (1, 6), (0, 2)]
    info = shared if stereo else [(0, 2), transform, (1, 6)]
    audio = info + sec + [(0b01100, 5), (128, 8), (0, 1)]  # k=3, X=128
    if stereo:
        audio += sec + [(0b01001, 5), (124, 8), (0, 1)]  # k=1, X=-64
    return packet(index, seq, stereo, bits(audio), metadata)


def packet(index, seq, stereo, data, metadata=b'\xb8\x01\x00'):
    payload = struct.pack('>H', 2 * len(data)) + data + metadata
    toc = [(0, 2), (seq, 10), (1, 2), (index, 4), (0b1101, 4), (0, 5)]
    if index <= 4 or 7 <= index <= 9:
        toc.append((0, 1))  # one audio substream at transmission rate
    toc += [(0, 10), (2, 2) if stereo else (0, 1), (0, 3), (1, 1),
            (0, 4), (1, 2), (1, 1), (len(payload), 11)]
    raw = bits(toc) + payload
    return b'\xac\x40' + struct.pack('>H', len(raw)) + raw


def window(n):
    alpha = 3 if n >= 1536 else 4 if n >= 768 else 4.5
    angles = [math.cos(math.pi * (j + .5) / 32) for j in range(32)]
    areas = []
    total = 0
    for i in range(n + 1):
        x = math.pi * alpha * math.sqrt(1 - (2 * i/n - 1)**2)
        total += math.fsum(math.exp(x * c) for c in angles)
        areas.append(total)
    rise = [math.sqrt(x / total) for x in areas[:-1]]
    return rise + rise[::-1]


def reference(n, k, gain, w):
    # Direct IMDCT with identical coded frames, one leading half-window.
    block = [gain * w[t] * math.cos(math.pi/n * (t + .5 + n/2) * (k + .5)) / n
             for t in range(2*n)]
    return block[:n] + [x + y for x, y in zip(block[:n], block[n:])] * 4


def filtered_at(signal, t, hz):
    # Direct convolution on the whole signal. Unlike polynomial interpolation
    # this accounts for high-frequency components at IMDCT window boundaries.
    scale = (20000 + min(hz, 48000) / 2) / hz
    taps = []
    products = []
    for i in range(math.floor(t) - 63, math.floor(t) + 65):
        angle = math.pi * (t - i)
        a = angle / 64
        w = .355768 + .487396 * math.cos(a) + .144232 * math.cos(2*a) + .012604 * math.cos(3*a)
        tap = w * (math.sin(scale * angle) / angle if angle else scale)
        taps.append(tap)
        if 0 <= i < len(signal):
            products.append(tap * signal[i])
    return math.fsum(products) / math.fsum(taps)


class Rates(unittest.TestCase):
    run_file = mono.Mono.run_file

    def test_all_clocks(self):
        for index, n in enumerate(LENGTHS):
            with self.subTest(index=index):
                packets = [coded_frame(index, seq, True) for seq in (1019, 1020, 1, 2, 3)]
                raw = b''.join(packets)
                summary, pcm = self.run_file(raw)
                step = Fraction(TICKS[index], 5)
                base = math.floor(4 * step)  # initial phase 1019 % 5
                skip = math.floor(5 * step) - base
                samples = TICKS[index]
                self.assertEqual((summary['sample_rate'], summary['frames'], summary['access_units']),
                                 (48000, samples, 5))
                self.assertEqual(self.run_file(raw, '--preroll', '1')[1], pcm[8 * skip:])
                self.assertEqual(self.run_file(packets[0])[0]['frames'], skip)
                self.run_file(raw, '--preroll', '5', reject=True)

                # Recover the source position from a single absolute clock.
                values = struct.unpack(f'<{2*samples}f', pcm)
                w = window(n)
                probes = set(range(0, samples, 53))
                for count in range(6):
                    edge = math.floor((count + 4) * step) - base
                    probes.update(range(max(0, edge - 3), min(samples, edge + 4)))
                for ch, k, gain in [(0, 3, 128.), (1, 1, -64.)]:
                    ref = reference(n, k, gain, w)
                    for m in sorted(probes):
                        t = (base + m) * n / step - 4 * n
                        y = filtered_at(ref, float(t), float(48000*n / step))
                        self.assertAlmostEqual(values[2*m+ch], y, delta=5e-8, msg=f'ch={ch}, m={m}')

                scale = 240000 if step.denominator != 1 else 48000
                delta = TICKS[index] if scale == 240000 else int(step)
                dsi = bits([(0, 10), (1, 1), (index, 4), (1, 9), (1, 1), (0, 31), (1, 5), (0, 6)])
                for start in (None, (1 << 40) + 11):
                    data, _ = movie([p[4:] for p in packets], [delta] * 5, scale=scale, dsi=dsi, start=start)
                    self.assertEqual(self.run_file(data, '--coded-stream', '1'), (summary, pcm))

    def test_fir_history_and_splice(self):
        # A splice after a complete five-phase cycle starts with phase zero.
        group = b''.join(coded_frame(3, seq, False) for seq in range(5))
        first, pcm = self.run_file(group)
        self.assertEqual((first['frames'], len(pcm)), (8008, 8008 * 4))
        self.assertEqual(self.run_file(group * 2)[1], pcm * 2)
        self.assertEqual(self.run_file(group * 2, '--preroll', '5')[1], pcm)
        self.run_file(group + coded_frame(4, 5, False), reject=True)
        self.run_file(group + coded_frame(3, 5, True), reject=True)
        self.run_file(group + coded_frame(3, 5, False)[:-1], reject=True)


if __name__ == '__main__':
    mono.TOOL = sys.argv.pop(1)
    unittest.main()
