# SPDX-License-Identifier: Apache-2.0
"""Part 1 stereo ASF through the CLI, checked against hand-derived L/R spectra."""
from itertools import accumulate
import math
import struct
import sys
import unittest

import ac4_mono_cli as mono
from ac4_mp4 import bits, movie

N = mono.N

# TS 103 190-1 Annex A, book 1. Each word codes one four-line band.
# X has +1 at bin 3, -1 at 4 and +1 at 10. Y has -1 at 3, +1 at 5 and 9.
X = (0b01100, 0b01000, 0b01101)
Y = (0b01011, 0b01110, 0b01110)


def spectral(words, scale):
    # One section, all bands active. Huffman symbol 60 keeps the scale.
    if not words:
        return [(scale, 8), (0, 1)]
    section = [(1, 4), (len(words) - 1, 5)] + [(word, 5) for word in words]
    return section + [(scale, 8)] + [(1, 1)] * (len(words) - 1) + [(0, 1)]


def pair(params=None, x=X, y=Y):
    # Tables 22–23. Both sf_info records precede either sf_data record.
    if params is None:
        info = [(0, 1), (0, 1), (1, 1), (len(x), 6), (0, 1), (1, 1), (len(y), 6)]
    else:
        info = [(1, 1), (1, 1), (len(x), 6)] + params
    return bits([(0, 2)] + info + spectral(x, 128) + spectral(y, 124))


def frame(seq, audio, rate=48000, *, sync=True, associate=None):
    # Tables 5, 9, 14 and 16. A second substream denotes Main + Associate.
    fs = int(rate == 48000)
    header = [(0, 2), (seq, 10), (0, 1), (fs, 1), (13, 4), (int(sync), 1), (1, 1), (0, 1)]
    if associate is None:
        header += [(1, 1), (0, 15)]
    else:
        header += [(0, 1), (2, 3), (0, 1), (2, 3), (0, 12)]
    payloads = []
    for index, data in enumerate([audio] if associate is None else [audio, associate]):
        header += [(0b10, 2), (0, fs + 1)]
        header += [(0, 1)] if not index else [(1, 1), (5, 3), (0, 1)]  # Commentary.
        header += [(int(sync), 1), (index, 2)]
        # -24 dBFS, no DRC or dialogue enhancement. The associated track
        # additionally signals three disabled main mix gain controls.
        metadata = bits([(96, 7), (0, 3 + index * 3), (2, 7), (0, 4)])
        payloads.append(struct.pack('>H', len(data) << 1) + data + metadata)
    header += [(0, 2), (len(payloads), 2)]
    if len(payloads) == 1:
        header += [(1, 1)]
    raw = bits(header + [(len(p), 11) for p in payloads]) + b''.join(payloads)
    return b'\xac\x40' + struct.pack('>H', len(raw)) + raw


def reference(blocks):
    # §5.5.3. I0 power series with alpha=3. The common I0(3 pi) cancels.
    kernel = []
    for i in range(N + 1):
        u = (3 * math.pi)**2 * (i / N) * (1 - i / N)
        kernel.append(math.fsum(u**k / math.factorial(k)**2 for k in range(25)))
    total = math.fsum(kernel)
    rise = [math.sqrt(x / total) for x in accumulate(kernel[:-1])]
    window = rise + rise[::-1]
    # Sum only the nonzero MDCT lines into two independent overlap buffers.
    pcm = [0.] * (2 * N * (len(blocks) + 1))
    for block, channels in enumerate(blocks):
        for ch, spectrum in enumerate(channels):
            for i, weight in enumerate(window):
                phase = math.pi / N * (i + .5 + N/2)
                value = math.fsum(x * math.cos(phase * (k + .5)) for k, x in spectrum.items())
                pcm[2 * (block * N + i) + ch] += value * weight / N
    return pcm[:-2*N]


class Stereo(unittest.TestCase):
    run_file = mono.Mono.run_file

    def test_spectra_and_overlap(self):
        # §5.3.2–4. X and Y carry scale factors 128 and 124 (gains 128 and 64).
        # Direct L/R uses unequal band counts, then shared framing covers all
        # four SAP modes, ending with a silent input to expose both tails.
        audio = [
            pair(x=X[:2]),
            pair([(0, 2)]),
            pair([(1, 2), (0b100, 3)]),  # M/S ends between adjacent bins 3 and 4
            pair([(2, 2)]),
            pair([(3, 2), (1, 1), (0b0101, 4), (0b000011, 6)]),  # +2, -5 -> alpha 2, -3
            # Sparse SAP: the unused pair resets prediction (§5.3.2, V1.2.1).
            pair([(3, 2), (0, 1), (0b101, 3), (0b0101, 4), (0b000011, 6)],
                 X + (0b01000, 0b01110), Y + (0b01110, 0b01011)),
            pair(x=(), y=()),
        ]
        expected = reference([
            ({3: 128, 4: -128}, {3: -64, 5: 64, 9: 64}),
            ({3: 128, 4: -128, 10: 128}, {3: -64, 5: 64, 9: 64}),
            ({3: 64, 4: -128, 10: 128}, {3: 192, 5: 64, 9: 64}),
            ({3: 64, 4: -128, 5: 64, 9: 64, 10: 128}, {3: 192, 4: -128, 5: -64, 9: -64, 10: 128}),
            ({3: 89.6, 4: -153.6, 5: 64, 9: 64, 10: 89.6}, {3: 166.4, 4: -102.4, 5: -64, 9: -64, 10: 166.4}),
            ({3: 89.6, 4: -153.6, 5: 64, 10: 128, 12: -128, 17: 64, 19: -64},
             {3: 166.4, 4: -102.4, 5: -64, 9: 64, 13: 64, 17: 192, 19: 64}),
            ({}, {}),
        ])
        for rate in (44100, 48000):
            sync = [i % 2 == 0 for i in range(len(audio))]
            packets = [frame((1018+i) % 1020 + 1, data, rate, sync=sync[i]) for i, data in enumerate(audio)]
            raw = b''.join(packets)
            summary, pcm = self.run_file(raw)
            self.assertEqual((summary['profile'], summary['stage'], summary['channels'], summary['speakers']),
                             ('ac4_stereo_asf', 'imdct', 2, ['L', 'R']))
            self.assertEqual((summary['sample_rate'], summary['frames'], summary['access_units'], summary['preroll']),
                             (rate, N * len(audio), len(audio), 0))
            for i, (actual, target) in enumerate(zip(struct.unpack(f'<{len(expected)}f', pcm), expected)):
                self.assertAlmostEqual(actual, target, delta=2e-8, msg=f'sample {i//2}, channel {i%2}')
            tail, samples = self.run_file(raw, '--preroll', '1')
            self.assertEqual(samples, pcm[8*N:])
            self.assertEqual(tail, dict(summary, preroll=1, frames=N * (len(audio)-1), access_units=len(audio)-1))
            dsi = bits([(0, 10), (int(rate == 48000), 1), (13, 4), (1, 9), (1, 1), (0, 31), (1, 5), (0, 6)])
            for start in (None, (1 << 36) + 123):
                data, _ = movie([p[4:] for p in packets], [N]*len(audio), scale=rate, dsi=dsi, sync=sync, start=start)
                self.assertEqual(self.run_file(data, '--coded-stream', '1'), (summary, pcm))
                self.assertEqual(self.run_file(data, '--coded-stream', '1', '--preroll', '1'), (tail, samples))

    def test_splice_and_boundaries(self):
        direct = pair(x=X[:2])
        first = frame(1, direct)
        splice = frame(0, pair([(2, 2)]))
        self.assertEqual(self.run_file(first + splice)[1], self.run_file(first)[1] + self.run_file(splice)[1])
        # A single PCM file retains the channel layout even across a splice or preroll.
        self.run_file(first + mono.frame(0, 1), reject=True)
        self.run_file(mono.frame(1, 1) + frame(2, direct), '--preroll', '1', reject=True)
        self.run_file(frame(1, direct, associate=pair()), reject=True)
        self.run_file(frame(1, direct, sync=False), reject=True)
        # Right track starts at bit 48. Only band 0 has a pulse. Two
        # escape words leave bands 1 and 2 empty. Bit 81 (one-based)
        # completes the last escape, as would the first metadata bit.
        escaped = direct[:6] + bits([(1, 4), (2, 5), (Y[0], 5), (1, 1), (1, 1),
                                     (124, 8), (1, 1), (0b0011, 4), (0b0011, 4)])
        self.assertEqual(self.run_file(first + frame(2, escaped))[1],
                         self.run_file(first + frame(2, pair(x=X[:2], y=Y[:1])))[1])
        for label, bad in (
            ('short audio_size', direct[:-1]),
            ('right SSF', direct[:1] + bytes([direct[1] | 0x10]) + direct[2:]),
            ('right reserved book', direct[:6] + bytes([direct[6] ^ 0xd0]) + direct[7:]),
            ('short right noise delta', escaped[:-1]),
            ('short SAP', bits([(0, 2), (1, 1), (1, 1), (3, 6), (3, 2), (1, 1), (0, 3)])),
        ):
            with self.subTest(case=label):
                self.run_file(first + frame(2, bad), reject=True)


if __name__ == '__main__':
    mono.TOOL = sys.argv.pop(1)
    unittest.main()
