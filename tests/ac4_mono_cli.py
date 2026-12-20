# SPDX-License-Identifier: Apache-2.0
"""Coded AC-4 mono through the command line, checked by direct cosine summation."""
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from ac4_mp4 import bits, movie

N = 2048


def frame(seq, sign, rate=48000, *, independent=True, speech=False, compat=0,
          metadata=b'\xb8\x01\x00', content=None, sized=True):
    # Long SIMPLE/ASF. Bands 0..15 are empty. Book 1 codes (0, ±1, 0, 0)
    # then the zero quad in band 16, bins 84 to 91. Scale factor 132.
    symbol = {1: (0b01110, 5), -1: (0b01001, 5), 0: (1, 1)}[sign]
    audio = bits([(0, 1), (int(speech), 1), (1, 1), (17, 6), (0, 4), (15, 5),
                  (1, 4), (0, 5), symbol, (1, 1), (132, 8), (0, 1)])
    payload = struct.pack('>H', len(audio) << 1) + audio + metadata
    header = [(0, 2), (seq, 10), (0, 1), (int(rate == 48000), 1), (13, 4),
              (int(independent), 1), (1, 1), (0, 1), (1, 1), (0, 1), (compat, 3), (0, 12)]
    if rate == 48000:
        header.append((0, 1))
    header.extend([(0, 1), (int(content is not None), 1)])
    if content is not None:
        header.extend([(content, 3), (0, 1)])
    header.extend([(int(independent), 1), (0, 4), (1, 2), (int(sized), 1)])
    if sized:
        header.append((len(payload), 11))
    raw = bits(header) + payload
    return b'\xac\x40' + struct.pack('>H', len(raw)) + raw


def reference():
    # Independent I0 quadrature and one MDCT coefficient, X[85] = 256.
    kernel = []
    angles = [math.cos(math.pi * (k + .5) / 32) for k in range(32)]
    for i in range(N + 1):
        x = 3 * math.pi * math.sqrt(1 - (2 * i / N - 1)**2)
        kernel.append(math.fsum(math.exp(x * c) for c in angles))
    total = math.fsum(kernel)
    rise = []
    value = 0
    for term in kernel[:-1]:
        value += term
        rise.append(math.sqrt(value / total))
    signal = [w * (256 / N) * math.cos(math.pi / N * (i + .5 + N/2) * 85.5)
              for i, w in enumerate(rise + rise[::-1])]
    return signal[:N] + [b - a for a, b in zip(signal[:N], signal[N:])] + [-v for v in signal[N:]]


class Mono(unittest.TestCase):
    def run_file(self, coded, *flags, reject=False):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'input'
            target = Path(tmp) / 'pcm'
            source.write_bytes(coded)
            result = subprocess.run([TOOL, 'decode', 'ac4-asf', source, target, *flags], capture_output=True)
            if reject:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse(target.exists())
                self.assertFalse(result.stdout)
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(result.stdout), target.read_bytes()

    def test_coded_samples_and_overlap(self):
        expected = reference()
        for rate in (44100, 48000):
            packets = [frame(i, sign, rate) for i, sign in zip([1019, 1020, 1], [1, -1, 0])]
            raw = b''.join(packets)
            summary, pcm = self.run_file(raw)
            self.assertEqual((summary['sample_rate'], summary['frames'], summary['channels']), (rate, 3*N, 1))
            values = struct.unpack(f'<{3*N}f', pcm)
            for actual, target in zip(values, expected):
                self.assertAlmostEqual(actual, target, delta=2e-8)
            self.assertEqual(self.run_file(raw, '--preroll', '1')[1], pcm[4*N:])
            dsi = bits([(0, 10), (int(rate == 48000), 1), (13, 4), (1, 9), (1, 1), (0, 42)])
            for start in (None, (1 << 36) + 123):
                data, _ = movie([p[4:] for p in packets], [N] * 3, scale=rate, dsi=dsi, start=start)
                self.assertEqual(self.run_file(data, '--coded-stream', '1'), (summary, pcm))
                self.assertEqual(self.run_file(data, '--coded-stream', '1', '--preroll', '2')[1], pcm[8*N:])
                self.run_file(data, '--coded-stream', '0', reject=True)

    def test_splice_and_failures(self):
        first = frame(2, 1)
        splice = frame(0, -1)
        self.assertEqual(self.run_file(first + splice)[1], self.run_file(first)[1] + self.run_file(splice)[1])
        dependent = frame(3, -1, independent=False)
        self.assertEqual(self.run_file(first + dependent), self.run_file(first + frame(3, -1)))
        for packet in (dependent, frame(3, -1)):
            bad = bytearray(packet)
            bad[6] ^= 0x20  # Global flag only.
            self.run_file(first + bad, reject=True)
        for size in range(3):
            self.run_file(first + frame(3, 1, metadata=bytes(size)), reject=True)
        for compat in (5, 6):
            self.run_file(frame(1, 1, compat=compat), reject=True)
        for data in (frame(1, 1, independent=False), first + frame(4, -1),
                     first + frame(3, 1, 44100), first + frame(3, 1, speech=True), first + splice[:-1]):
            self.run_file(data, reject=True)
        self.run_file(first, '--preroll', '1', reject=True)

    def test_metadata_scope(self):
        # With no substream_size, the remaining bytes after metadata can
        # belong to raw_ac4_frame's trailing fill_area (tables 2, 14, 16).
        padded = b'\xb8\x01\x00\x55'
        self.assertEqual(self.run_file(frame(1, 1, metadata=padded, sized=False)), self.run_file(frame(1, 1)))
        self.run_file(frame(1, 1, metadata=padded), reject=True)
        # Only an associated mono signal carries pan_associated.
        assoc = bits([(96, 7), (0, 4), (128, 8), (0, 2), (2, 7), (0, 4)])
        for content in (2, 3, 5):
            good = frame(1, 1, content=content, compat=2, metadata=assoc)
            report, pcm = self.run_file(good)
            self.assertEqual(report['input_dialnorm_dbfs'], {'min': -24, 'max': -24})
            self.assertEqual(pcm, self.run_file(frame(1, 1))[1])
            short = frame(1, 1, content=content, compat=2, metadata=assoc[:-1])
            self.run_file(short + frame(2, 1), reject=True)
        # Loudness extension, DC flag, dialogue gain and pan, C classifier,
        # event probability, then DRC and dialogue enhancement flags.
        fields = [(87, 7), (3, 2), (0, 6), (0, 10), (1, 1), (4, 5), (15, 4),
                  (3, 2), (1, 1), (0, 2), (1, 1), (55, 8), (7, 3), (1, 1), (3, 4)]
        metadata = bits(fields + [(2, 7), (0, 4)])
        second = frame(2, -1, content=4, metadata=metadata)
        summary, pcm = self.run_file(frame(1, 1) + second, '--preroll', '1')
        self.assertEqual(summary['input_dialnorm_dbfs'], {'min': -23, 'max': -21.75})
        self.assertEqual(pcm, self.run_file(frame(1, 1) + frame(2, -1), '--preroll', '1')[1])
        for size in (0, 1, 127):
            bad = bits(fields + [(size, 7), (0, 4)])
            self.run_file(frame(1, 1, content=4, metadata=bad), reject=True)


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    unittest.main()
