# SPDX-License-Identifier: Apache-2.0
"""An independent DTS programme added to an ExSS mix, on the same or the other clock family."""
import argparse
from pathlib import Path
import random
from struct import iter_unpack
import subprocess
import tempfile
import unittest

from dts_hd_mp4_cli import hd
from dts_mp4_cli import rows
from fixtures.dts_embedded import split
from fixtures.dts_mix import Direct, mix_au
from fixtures.mix_resample import cross_clock

# Table 5-5 Core SFREQ codes. The synthetic Core subbands do not depend on the rate.
SFREQ = {32000: 3, 44100: 8, 48000: 13}
TICKS = 512  # Samples per AU on either clock.


def at_rate(core, rate):
    data = bytearray(core)
    data[8] = (data[8] & 0xc3) | SFREQ[rate] << 2
    return bytes(data)


def frames(data, channels):
    return tuple(iter_unpack('<' + 'f' * channels, data))


def output_length(count, input_rate, output_rate):
    return -(-count * output_rate // input_rate)


class ExternalMix(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.cores = hd(cls.root / 'core-varying.dts').samples
        cls.surround = tuple(split(au)[0] for au in hd(cls.root / 'fixed.dts').samples)

    def programme(self, name, count, rate, *, shift=0, surround=False):
        """Two independent assets. The main gain falls to zero in AU 1, then stays there."""
        cores = [at_rate(self.cores[(i + shift) % 3], rate) for i in range(count + 1)]
        if surround:
            first = [at_rate(self.surround[(i + shift) % len(self.surround)], rate) for i in range(count)]
            units = [mix_au((x, y), (None, Direct((0, 0, 61, 55, 49, 31, 16, 11) if i else 61)),
                            channels=(6, 2), layouts=(2, 15), clock=rate, rates=(rate, rate))
                     for i, (x, y) in enumerate(zip(first, cores[1:]))]
        else:
            units = [mix_au((x, y), (None, Direct(61 if i == 0 else 0)), order=(1 - i % 2, i % 2),
                            clock=rate, rates=(rate, rate))
                     for i, (x, y) in enumerate(zip(cores, cores[1:]))]
        path = self.root / name
        path.write_bytes(b''.join(units))
        return path

    def decode(self, main, *opts, reject=False):
        dst = self.root / 'mix.f32'
        dst.unlink(missing_ok=True)
        proc = subprocess.run([args.streams, 'decode', 'dts-mix', main, dst, '--presentation', '0', *opts],
                              text=True, capture_output=True)
        if reject:
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertFalse(dst.exists())
            return proc.stderr
        self.assertEqual(proc.returncode, 0, proc.stderr)
        report, = rows(proc.stdout)
        data = dst.read_bytes()
        self.assertEqual(len(data), report['channels'] * report['frames'] * 4)
        return report, data

    def check(self, main_rate, external_rate, main_units, external_units, *, surround=False):
        main = self.programme('main.dts', main_units, main_rate, surround=surround)
        external = self.programme('external.dts', external_units, external_rate, shift=1)
        alone, base = self.decode(main)
        ext_report, ext_data = self.decode(external)
        report, data = self.decode(main, '--external', external)
        converted = main_rate != external_rate
        channels = report['channels']
        self.assertEqual({k: report[k] for k in ('sample_rate', 'frames', 'speakers', 'access_units')},
                         {k: alone[k] for k in ('sample_rate', 'frames', 'speakers', 'access_units')})
        self.assertNotIn('external', alone)
        # The external programme contributes from the first main sample to its own end.
        total = output_length(ext_report['frames'], external_rate, main_rate) if converted else ext_report['frames']
        mixed = min(total, report['frames'])
        self.assertIs(report['external']['converted'], converted)
        self.assertEqual(report['external'], {
            'presentation': 0, 'asset_mask': 3, 'access_units': external_units, 'sample_rate': external_rate,
            'frames': TICKS * external_units, 'converted': converted,
            **({'lookahead_samples': 79 if external_rate < main_rate else 72} if converted else {}),
            'mixed_frames': mixed, 'trailing_frames': max(0, total - report['frames']),
            'speakers': ['FL', 'FR']})
        actual, plain = frames(data, channels), frames(base, channels)
        source = frames(ext_data, 2)
        lanes = [report['speakers'].index(s) for s in ('FL', 'FR')]
        # Past the external end the main mix is unchanged, bit for bit.
        self.assertEqual(actual[mixed:], plain[mixed:])
        self.assertGreater(max(abs(a - b) for u, v in zip(actual, plain) for a, b in zip(u, v)), 0.01)
        # Reference instants: both ends, AU edges and a random spread.
        rng = random.Random(main_rate + external_rate + main_units)
        picks = set(range(0, 300)) | set(range(mixed - 200, mixed)) | set(rng.sample(range(mixed), 300))
        picks |= {k * TICKS + d for k in range(1, main_units) for d in (-1, 0, 1) if k * TICKS + d < mixed}
        positions = sorted(picks)
        added = cross_clock(source, external_rate, main_rate, positions) if converted else [source[n] for n in positions]
        peak = max(abs(v) for f in source for v in f)
        for n, extra in zip(positions, added):
            want = list(plain[n])
            for lane, value in zip(lanes, extra):
                want[lane] += value
            for ch, (value, ref) in enumerate(zip(actual[n], want)):
                self.assertAlmostEqual(value, ref, delta=1e-6 * max(1.0, peak), msg=f'frame {n}, channel {ch}')
        # A later start equals the same interval of the whole mix.
        for skip in (1, 5):
            primed, part = self.decode(main, '--external', external, '--preroll', str(skip))
            self.assertEqual(part, data[skip * TICKS * channels * 4:])
            self.assertEqual(primed['external']['mixed_frames'], max(0, mixed - skip * TICKS))
            self.assertEqual(primed['external']['trailing_frames'], report['external']['trailing_frames'])
        return report

    def test_up_conversion_shorter_external(self):
        # 30 AUs at 44.1 kHz end before 48 kHz frame 16,719, ahead of the 40-AU main end.
        report = self.check(48000, 44100, 40, 30)
        self.assertEqual(report['external']['mixed_frames'], 16719)

    def test_up_conversion_longer_external(self):
        report = self.check(48000, 44100, 20, 30)
        self.assertEqual(report['external']['trailing_frames'], 16719 - 20 * TICKS)

    def test_down_conversion(self):
        # 45 AUs at 48 kHz end at 44.1 kHz frame 21,168, past the 40-AU main end.
        report = self.check(44100, 48000, 40, 45)
        self.assertEqual(report['external']['trailing_frames'], 21168 - 40 * TICKS)

    def test_same_clock(self):
        for rate in (48000, 44100):
            with self.subTest(rate=rate):
                self.check(rate, rate, 12, 9)

    def test_speaker_identity(self):
        # The stereo programme adds to FL and FR of a 5.1 mix.
        report = self.check(48000, 44100, 9, 12, surround=True)
        self.assertEqual(report['speakers'], ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'])

    def test_rejections(self):
        main = self.programme('main.dts', 4, 48000)
        surround = self.programme('wide.dts', 4, 48000, surround=True)
        self.assertIn('external unsupported_dts_external_mix_speakers',
                      self.decode(main, '--external', surround, reject=True))
        slow = self.programme('slow.dts', 4, 32000)
        self.assertIn('external unsupported_dts_external_mix_clock',
                      self.decode(main, '--external', slow, reject=True))
        # The external programme follows the dts-mix input rules.
        self.assertIn('external byte 0: unsupported_dts_exss_presentation',
                      self.decode(main, '--external', self.root / 'core-varying.dts', reject=True))
        self.assertIn('requires --external', self.decode(main, '--external-presentation', '0', reject=True))
        self.assertIn('external', self.decode(main, '--external', main, '--external-presentation', '3',
                                              reject=True))


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('streams')
    parser.add_argument('fixture')
    args, rest = parser.parse_known_args()
    unittest.main(argv=[__file__, *rest])
