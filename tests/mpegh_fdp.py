# SPDX-License-Identifier: Apache-2.0
"""MPEG-H frequency-domain prediction (FDP) against an integer reference and direct synthesis."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from fixtures.mpegh_fd import N
from fixtures.mpegh_fdp import LINES, Decoder, reference, taps
from fixtures.mpegh_fdp_vectors import LIMITS, NARROW, ORDER, ROUNDING, SWITCHES, TRANSITIONS, VOICED, VOICED_AU1_ALT
from mpegh_mp4 import CFG, STEREO, SYNC, packet

TOOL = ROM = None
TRIM_WHOLE = packet(17, b'\xa4\0')  # Remove 1,024 samples from the start of the next AU.


def payloads(sequence):
    return [bytes.fromhex(code) for code, _ in sequence]


def frames(sequence):
    return [frame for _, frame in sequence]


def raw(sequence, before=None):
    before = before or {}
    return SYNC + CFG + b''.join(before.get(i, b'') + packet(2, au) for i, au in enumerate(payloads(sequence)))


class Availability(unittest.TestCase):
    def test_flagged_dependent_long_window(self):
        # The disabled decoder stops at fdp_data_present even when the
        # following spacing index is incomplete or the band limit is low.
        first, second = payloads(VOICED)[:2]
        # Common long window, max_sfb=0 on both sides, indices 200/120.
        for au in (second, second[:4], bytes.fromhex('0802191c84c8bc20')):
            with self.subTest(size=len(au)), \
                    library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
                self.assertEqual(reader.push(first)[1].frames, N)
                with self.assertRaises(ooa.Error) as error:
                    reader.push(au)
                self.assertEqual(error.exception.status_name, 'unsupported')
                self.assertEqual(error.exception.diagnostic['message'], 'unsupported MPEG-H FDP')
                self.assertEqual(error.exception.diagnostic['access_unit'], 1)


class Base(unittest.TestCase):
    largest = 0.
    samples = 0

    @classmethod
    def setUpClass(cls):
        cls.s1, cls.s2 = taps(ROM)

    @classmethod
    def tearDownClass(cls):
        if cls.samples:
            print(f'\n{cls.__name__}: {cls.samples} PCM values, largest error {cls.largest:.3g} of 3e-8 + 1.2e-7 |x|')

    def decode(self, sequence):
        with library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
            return list(reader.decode(payloads(sequence)))

    def check(self, blocks, expected):
        self.assertEqual(len(blocks) * N, len(expected))
        for i, block in enumerate(blocks):
            self.assertEqual((block.frames, block.channels), (N, 2))
            for n in range(N):
                for ch in range(2):
                    want = expected[i * N + n][ch]
                    # 3e-8 absolute plus one binary32 step of the output sample.
                    error = abs(block.pcm[2 * n + ch] - want) / (3e-8 + 1.2e-7 * abs(want))
                    self.assertLessEqual(error, 1., f'AU {i}, sample {n}, channel {ch}')
                    type(self).largest = max(type(self).largest, error)
            type(self).samples += 2 * N

    def sequence(self, vectors):
        blocks = self.decode(vectors)
        self.check(blocks, reference(frames(vectors), self.s1, self.s2))
        return blocks


class Prediction(Base):

    def test_voiced_two_channels(self):
        blocks = self.sequence(VOICED)
        # The prediction carries most of each dependent AU. Without it the
        # same payloads would be far from the decoded PCM.
        decoder = Decoder(self.s1, self.s2)
        for i, frame in enumerate(frames(VOICED)):
            _, estimates = decoder.spectra(frame)
            lines = [sum(1 for e in estimate if e) for estimate in estimates]
            if i:
                self.assertTrue(all(count > 30 for count in lines), (i, lines))
            else:
                self.assertEqual(lines, [0, 0])
        plain = reference([frame for frame in frames(VOICED)], [0] * 129, [0] * 129)
        difference = max(abs(blocks[1].pcm[2 * n + ch] - plain[N + n][ch]) for n in range(N) for ch in range(2))
        self.assertGreater(difference, .1)

    def test_previous_spectrum_only(self):
        # Keep AUs 2-4 bit-identical and change only AU 1. Their spectra
        # may differ only on lines where either history predicts.
        altered = list(VOICED)
        altered[1] = VOICED_AU1_ALT
        self.assertEqual(payloads(altered)[2:], payloads(VOICED)[2:])
        original, changed = self.sequence(VOICED), self.sequence(altered)
        first, second = Decoder(self.s1, self.s2), Decoder(self.s1, self.s2)
        for i, (a, b) in enumerate(zip(frames(VOICED), frames(altered))):
            (sa, ea), (sb, eb) = first.spectra(a), second.spectra(b)
            if i < 2:
                continue
            predicted = {k for e in (ea[0], eb[0]) for k in range(LINES) if e[k]}
            moved = {k for k in range(N) if sa[0][k] != sb[0][k]}
            self.assertTrue(moved and moved <= predicted, (i, sorted(moved - predicted)))
            self.assertEqual(sa[1], sb[1])  # The right channel is unchanged.
            self.assertNotEqual(original[i].pcm[0::2], changed[i].pcm[0::2])
            self.assertEqual(original[i].pcm[1::2], changed[i].pcm[1::2])

    def test_independent_switches_and_index_range(self):
        self.sequence(SWITCHES)

    def test_flags_below_prediction_bandwidth(self):
        self.sequence(NARROW)
        # A flag with max_sfb ending at line 132 predicts nothing: the same
        # spectra decode alike with the flag removed from the reference.
        decoder = Decoder(self.s1, self.s2)
        decoder.spectra(frames(NARROW)[0])
        _, estimates = decoder.spectra(frames(NARROW)[1])
        self.assertEqual(estimates[0], [0] * LINES)
        self.assertTrue(any(estimates[1]))

    def test_window_transitions(self):
        self.sequence(TRANSITIONS)

    def test_coded_domain_before_tns_and_stereo(self):
        self.sequence(ORDER)

    def test_saturated_and_zero_gain_histories(self):
        self.sequence(LIMITS)
        decoder = Decoder(self.s1, self.s2)
        decoder.spectra(frames(LIMITS)[0])
        left, right = decoder.history
        self.assertEqual((left.previous[17], right.previous[11]), (31775, -31775))
        self.assertEqual(left.previous[8:10], [0, 0])  # Scale 110 has zero gain.
        self.assertEqual(right.previous[5], 2048)  # q=182 uses the q=181 entry: 65527 * 32 / 1024.

    def test_full_scale_rounding(self):
        # (49152 + 18432) * 31775 + 16384 exceeds INT32_MAX. Preserve
        # the full estimate in the spectrum, clamping only its history.
        self.sequence(ROUNDING)
        decoder = Decoder(self.s1, self.s2)
        estimates = [decoder.spectra(frame)[1] for frame in frames(ROUNDING)]
        self.assertEqual([ch[2] for ch in estimates[2]], [-65536, 65536])
        self.assertEqual([ch[2] for ch in estimates[3]], [29789, -29789])

    def test_independent_reentry(self):
        # A second independent AU resets the histories. The dependent AU
        # after it matches a fresh decode, including the overlap tail.
        repeated = VOICED + VOICED
        blocks = self.sequence(repeated)
        fresh = self.decode(VOICED)
        self.assertEqual([b.pcm for b in blocks[len(VOICED) + 1:]], [b.pcm for b in fresh[1:]])

    def test_reset_trim_and_preroll(self):
        pcm = [b.pcm for b in self.decode(VOICED)]
        with library.mpegh_reader() as reader:
            # Trim all of AU 1. It still advances both FDP histories.
            blocks = list(reader.decode([raw(VOICED, {1: TRIM_WHOLE})]))
            self.assertEqual([b.frames for b in blocks], [N, 0, N, N, N])
            self.assertEqual([b.pcm for b in blocks[2:]], pcm[2:])
            reader.reset()
            data = raw(VOICED)
            blocks = list(reader.decode(data[i:i + 3] for i in range(0, len(data), 3)))
            self.assertEqual([b.pcm for b in blocks], pcm)
            reader.reset()
            blocks = list(reader.decode([raw(VOICED)], preroll=2))
            self.assertEqual([b.pcm for b in blocks], pcm[2:])

    def test_damaged_access_units(self):
        aus = payloads(VOICED)
        pcm = [b.pcm for b in self.decode(VOICED)]
        # The left fdp_spacing_index occupies bits 28-35 of each dependent
        # AU. A trailing byte leaves eight bits after the AU alignment.
        for bad in (aus[2][:4], aus[2] + b'\0'):
            with self.subTest(size=len(bad)), \
                    library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
                self.assertEqual([reader.push(au)[1].pcm for au in aus[:2]], pcm[:2])
                with self.assertRaises(ooa.Error) as error:
                    reader.push(bad)
                self.assertEqual(error.exception.status_name, 'corrupt')
                d = error.exception.diagnostic
                self.assertEqual((d['access_unit'], d['sample']), (2, 2 * N))
                with self.assertRaises(ooa.Error) as again:
                    reader.push(aus[2])
                self.assertEqual(again.exception.diagnostic, d)
                reader.reset()
                self.assertEqual([b.pcm for b in reader.decode(aus)], pcm)


class Files(Base):
    def run_tool(self, data, *options):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'input.mhas', Path(tmp) / 'out.f32le'
            source.write_bytes(data)
            result = subprocess.run([TOOL, 'decode', 'mpegh-fd', source, target, *options],
                                    capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(result.stdout), target.read_bytes()

    def test_cli_matches_reader(self):
        for vectors in (VOICED, TRANSITIONS):
            expected = [struct.pack(f'<{2 * N}f', *b.pcm) for b in self.decode(vectors)]
            info, data = self.run_tool(raw(vectors))
            self.assertEqual((info['channels'], info['frames'], info['access_units']),
                             (2, len(vectors) * N, len(vectors)))
            self.assertEqual(data, b''.join(expected))
            info, data = self.run_tool(raw(vectors), '--preroll', '2')
            self.assertEqual(data, b''.join(expected[2:]))


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    parser = argparse.ArgumentParser()
    parser.add_argument('library')
    parser.add_argument('python')
    parser.add_argument('tool', nargs='?')
    parser.add_argument('--rom', help='libmpegh f7ff0ac decoder/ia_core_coder_rom.c of an OOA_MPEGH_FDP build')
    args = parser.parse_args()
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python)
    import ooa
    library = ooa.Library(args.library)
    TOOL, ROM = args.tool, args.rom
    suites = ['Prediction'] + (['Files'] if TOOL else []) if ROM else ['Availability']
    unittest.main(argv=sys.argv[:1], defaultTest=suites)
