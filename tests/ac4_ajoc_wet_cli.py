# SPDX-License-Identifier: Apache-2.0
"""A-JOC PCM from direct IMDCT and QMF sums, impulse convolution and ducking."""
from array import array
from cmath import exp, pi
from pathlib import Path
import re
import struct
import sys
import unittest

from ac4_ajoc_cli import AjocFile, frame, mp4, program
from ac4_switch_cli import reference
from fixtures.ac4_wet import matrix, wet_program


def tables(header):
    # The companion table test checks these constants against the ETSI
    # attachment and PDF. The sums below start from the coded spectra.
    source = Path(header).read_text(encoding='utf-8')
    qwin = source.split('qwin[640]', 1)[1].split('}', 1)[0]
    coeffs = []
    for region in range(3):
        block = source.split(f'decorr_k{region}[3]', 1)[1].split('};', 1)[0]
        coeffs.append([tuple(map(float, row.split(','))) for row in re.findall(r'\{([^{}]+)\}', block)])
    return array('f', map(float, re.findall(r'float\(([^)]+)\)', qwin))), coeffs


def analyze(lines, amplitudes):
    # Part 1 Pseudocode 65. Place all frames, including the final right
    # half-window, on one time axis. Index each tap from the newest sample.
    blocks = [(2048, [(k, a) for k in lines]) for a in amplitudes]
    pcm = array('f', reference(blocks + [(2048, [])]))
    modulation = [[exp(1j*pi/128 * (sb+.5) * (2*n-1)) for n in range(128)] for sb in range(64)]
    for t in range(32 * len(blocks) + 5):
        last = 2048 - 352 - 6*64 + t*64 + 63
        u = [sum(QWIN[i]*pcm[last-i] for i in range(n, 640, 128)) for n in range(128)]
        yield [sum(v*m for v, m in zip(u, row)) for row in modulation]


def synthesize(slots):
    # Pseudocode 66. Scatter each slot directly to its ten synthesis
    # hops, keeping only samples on the five-AU delivery timeline.
    output = [0.] * (5*2048)
    modulation = [[exp(1j*pi/128 * (sb+.5) * (2*n-255))/64 for sb in range(64)] for n in range(128)]
    for t, bands in enumerate(slots):
        v = [sum(x*m for x, m in zip(bands, row)).real for row in modulation]
        for i, w in enumerate(QWIN):
            sample = 64*t + i - 289
            if 0 <= sample < len(output):
                output[sample] += w * v[i % 128]
    return output


def response(a, delay, count):
    # Divide the reversed polynomial by the denominator to obtain the
    # all-pass impulse response including its leading delay (Table 198).
    h = [0.] * delay
    for i in range(count - delay):
        numerator = a[-1-i] if i < len(a) else 0.
        h.append(numerator - sum(v*h[-k] for k, v in enumerate(a[1:], 1)))
    return h


def decorrelate(slots, filter_id):
    # Part 1 Pseudocodes 111–114. Convolve the entire sequence per
    # subband. Compute the attenuation from the input per 15-band group.
    out = [[0j] * 64 for _ in slots]
    kernels = [response(region[filter_id], delay, len(slots))
               for region, delay in zip(COEFFS, (7, 10, 12))]
    edges = (*range(10), 11, 14, 18, 23, 35, 64)
    for lo, hi in zip(edges, edges[1:]):
        h = kernels[0 if lo < 7 else 1 if lo < 23 else 2]
        peak = smooth = diff = 0.
        for t, x in enumerate(slots):
            energy = sum(abs(v)**2 for v in x[lo:hi])
            peak = max(peak * .76592833836465, energy)
            smooth = (3*smooth + energy) / 4
            diff = (3*diff + (peak - energy)) / 4
            gain = smooth / (1.5*(diff+1e-9)) if 1.5*diff > smooth else 1.
            for sb in range(lo, hi):
                out[t][sb] = gain * sum(h[t-i]*slots[i][sb] for i in range(t+1))
    return out


def expected_pcm():
    left = list(analyze((1, 385, 1201), (16, 1/16, 1/16, 8, 1)))
    right = list(analyze((33, 401, 1261), (2, 8, 1/32, 2, 16)))
    # Part 2 Pseudocode 18. All three target matrices share a linear
    # ramp. Fade in from slot 0, then out from the fifth AU (slot 128).
    # Applying the ramp before the matrix product would square the gain.
    ramp = [min(1, (t+1)/64, max(0, 1-(t-127)/36)) for t in range(len(left))]
    coarse, fine = 205/1024, 205/2048
    a, b = 5*coarse, -10*fine
    w = [3*coarse]*3 + [2*coarse]*11 + [-2*coarse]*50
    # Each decorrelator receives a distinct weighted sum of the inputs.
    u0, u1, u2 = [], [], []
    for g, left_bands, right_bands in zip(ramp, left, right):
        u0.append([g*(abs(k)*a*x + 3*fine*b*y) for k, x, y in zip(w, left_bands, right_bands)])
        u1.append([g*2*coarse*a*x for x in left_bands])
        u2.append([g*5*fine*b*y for y in right_bands])
    rows = ([], [], [])
    wet = decorrelate(u0, 0), decorrelate(u1, 2), decorrelate(u2, 1)
    for g, left_bands, right_bands, y0, y1, y2 in zip(ramp, left, right, *wet):
        rows[0].append([g*(a*x + k*p - 2*coarse*q) for x, k, p, q in zip(left_bands, w, y0, y1)])
        rows[1].append([g*(b*x - 3*fine*p + 5*fine*q) for x, p, q in zip(right_bands, y0, y2)])
        rows[2].append([g*4*coarse*p for p in y0])
    return [synthesize(row) for row in rows]


class WetObjects(AjocFile):
    kind = 'ac4-ajoc-wet'

    def test_reconstruction_and_clock(self):
        packets = wet_program()
        raw = b''.join(packets)
        report, data = self.run_file(raw)
        self.assertEqual((report['profile'], report['stage']), ('ac4_ajoc_wet_objects', 'ajoc_wet_qmf'))
        self.assertEqual(report['max_decorrelators'], 3)
        self.assertNotIn('lfe_signal_index', report)
        self.assertEqual((report['channels'], report['objects'], report['ajoc_downmix_count'],
                          report['object_count'], report['sample_rate'], report['frames']),
                         (3, 3, 5, 3, 48000, 10240))
        actual = struct.unpack('<30720f', data)
        for ch, expected in enumerate(expected_pcm()):
            error = max(abs(x-y) for x, y in zip(actual[ch::3], expected))
            self.assertLess(error, 4e-9, f'object {ch}')
        # The wet-only row starts after seven low-band delay slots less
        # the synthesis trim, followed by one zero window tap.
        wet = actual[2::3]
        self.assertEqual(next(i for i, v in enumerate(wet) if v), 7*64 - 289 + 1)
        self.assertGreater(max(map(abs, wet)), 1e-4)
        self.assertEqual(self.run_file(raw * 2)[1], data * 2)
        self.assertEqual(self.run_file(raw, '--preroll', '2')[1], data[4096*12:])
        movie = mp4(packets, objects=3)
        self.assertEqual(self.run_file(movie, '--coded-stream', '1', '--timeline', 'movie')[1],
                         data[2015*12:4150*12])
        self.run_file(raw, kind='ac4-ajoc-objects', reject=True)

    def test_lfe_bypass(self):
        # Part 2 Pseudocode 15. With only dynamic full-band objects, no
        # L/R/C bed precedes LFE. Its gain is unity through both banks.
        packets = wet_program(lfe=True)
        raw = b''.join(packets)
        report, data = self.run_file(raw)
        self.assertEqual((report['channels'], report['objects'], report['ajoc_downmix_count'],
                          report['object_count'], report['max_decorrelators'], report['lfe_signal_index']),
                         (4, 4, 6, 4, 3, 0))
        actual = struct.unpack('<40960f', data)
        lfe = synthesize(analyze((0,), (32, 2, 1, 16, .5)))
        self.assertLess(max(abs(x-y) for x, y in zip(actual[::4], lfe)), 4e-9)
        # Adding LFE cannot change the five full-band matrix inputs.
        _, plain = self.run_file(b''.join(wet_program()))
        self.assertEqual(b''.join(data[i+4:i+16] for i in range(0, len(data), 16)), plain)
        movie = mp4(packets, mode=4, objects=3)
        self.assertEqual(self.run_file(movie, '--coded-stream', '1', '--timeline', 'movie')[1],
                         data[2015*16:4150*16])
        self.run_file(raw, kind='ac4-ajoc-objects', reject=True)

    def test_lfe_metadata_and_dimensions(self):
        # §6.2.3.4. DE has three full-band flags and five coefficients
        # per dialogue object. OAMD has a fourth entry, the leading LFE,
        # here with -6 dB and no position. All point objects are inactive.
        dialogue = [(1, 1), (0, 1), (2, 2), (1, 3), (0, 5)]
        fields = [(1, 1), (0, 1), (1, 3), (0, 8), (0, 1), (0, 3), (20, 6), (0, 1)] + [(2, 2)]*3
        altered = frame(4, 0, objects=3, matrix=matrix(0), dialogue=dialogue, update_fields=fields)
        self.assertEqual(self.run_file(altered)[1], self.run_file(frame(4, 0, objects=3, matrix=matrix(0)))[1])
        report, data = self.run_file(frame(4, 0, objects=17, compat=3))
        self.assertEqual((report['objects'], report['max_decorrelators'], len(data)), (18, 0, 18*2048*4))
        self.run_file(frame(4, 0, objects=18, compat=7), reject=True)

    def test_wet_predictor_and_sparse_enable(self):
        # Only the last decorrelator is enabled, so only one sparse mask
        # bit follows the five dry bits. Indices 0 and 6 select D0.
        def packet(seq, count, wet, delta=False):
            fields = [(count, 3), (1, count), (1, 1), (1, 2), (0, 11), (31, 5), (16, 5), (1, 1)]
            fields += [(0, 1), (1, 1), (0, 1), (1, 1)] if delta else [(1, 1), (15, 4)]
            return frame(3, seq, objects=1, matrix=fields + [wet], independent=seq == 0, rate=44100)

        start = packet(0, 7, (0x34, 6))
        absolute = packet(1, 7, (0xd4, 8))
        # WET_COARSE_DT +1 and DRY_COARSE_DT +0 yield indices 14, 30.
        delta = packet(1, 7, (3, 2), delta=True)
        report, pcm = self.run_file(start + delta)
        self.assertEqual((report['sample_rate'], report['max_decorrelators']), (44100, 7))
        self.assertEqual(self.run_file(start + absolute)[1], pcm)
        single = packet(0, 1, (0x34, 6)) + packet(1, 1, (0xd4, 8))
        self.assertEqual(self.run_file(single)[1], pcm)
        # Sequence zero permits a layout change. The maximum count
        # describes the entire file even after draining the first segment.
        joined, data = self.run_file(start + delta + single)
        self.assertEqual(joined['max_decorrelators'], 7)
        self.assertEqual(data, pcm * 2)
        self.assertNotEqual(self.run_file(start + packet(1, 7, (0x34, 6)))[1], pcm)
        self.run_file(start + packet(1, 1, (0xd4, 8)), reject=True)

    def test_dry_and_pre_gain(self):
        dry = b''.join(program(3))
        report, pcm = self.run_file(dry)
        self.assertEqual(report['max_decorrelators'], 0)
        self.assertEqual(pcm, self.run_file(dry, kind='ac4-ajoc-objects')[1])
        # One sparse row, L=30, W0=13. Changing the metadata leaves
        # the reconstructed signal available to a downstream renderer.
        row = [(1, 3), (3, 2), (1, 2), (0, 11), (31, 5), (16, 5), (3, 2), (15, 4), (0x34, 6)]
        inactive = [(1, 1), (0, 1), (1, 3), (0, 8), (2, 2)]
        _, neutral = self.run_file(frame(3, 0, objects=1, matrix=row))
        _, muted = self.run_file(frame(3, 0, objects=1, matrix=row, update_fields=inactive, dialnorm=88))
        self.assertEqual(muted, neutral)
        self.assertNotEqual(neutral, self.run_file(frame(3, 0, objects=1))[1])


if __name__ == '__main__':
    AjocFile.tool = sys.argv[1]
    QWIN, COEFFS = tables(sys.argv[2])
    unittest.main(argv=sys.argv[:1])
