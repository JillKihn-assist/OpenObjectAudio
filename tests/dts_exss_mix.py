# SPDX-License-Identifier: Apache-2.0
"""Sample-level checks for DTS-HD presentations that combine multiple active assets."""
import argparse
from math import sqrt
from pathlib import Path
from struct import iter_unpack, pack
import subprocess
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express import tonal, wrap
from dts_express_container import mkv_entry, movie
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track
from fixtures.dts_embedded import asset, bits, multiplex, split
from fixtures.dts_mix import Direct, Matrix, mix_au, stereo_mix


def frames(data, channels=2):
    return tuple(iter_unpack('<' + 'f' * channels, data))


def gain(db):
    """Nearest Q15 value at a known D.11 scale, with the equal-power row."""
    return round(32768 * (sqrt(0.5) if db == -3 else 10 ** (db / 20)))


def ramp(a, b, i):
    """C.7 linear interpolation between integer endpoints, rounded half up."""
    return ((512 - i) * a + i * b + 256) // 512


def direct_mix(cores, external=False, descriptor=False):
    alternate = cores[1:] + cores[:1]
    if not external:
        return stereo_mix(cores)
    if descriptor:
        # An explicit ID 0 descriptor refers to the same external Core
        # via the low bit of nuCoreExtensionMask.
        primary = (bits((2, 0), (2, 0), (12, 1)), bytes(4))
        return tuple(a + mix_au((primary, b), (None, Direct(61 if i == 0 else 0)), order=(i % 2, 1 - i % 2))
                     for i, (a, b) in enumerate(zip(cores, alternate)))
    # Asset 0 uses the preceding Core. Only ID 1 has an ExSS descriptor.
    return tuple(a + mix_au((a, b), (None, Direct(61 if i == 0 else 0)), order=(1,), masks=(3,))
                 for i, (a, b) in enumerate(zip(cores, alternate)))


class MixedAudio(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.cores = hd(cls.root / 'core-varying.dts').samples
        cls.alt = cls.cores[1:] + cls.cores[:1]
        cls.surround = tuple(split(au)[0] for au in hd(cls.root / 'fixed.dts').samples)

    def decode(self, units, *opts, mode='mix', reject=False):
        src, dst = self.root / 'mix.dts', self.root / 'mix.f32'
        src.write_bytes(b''.join(units))
        dst.unlink(missing_ok=True)
        proc = subprocess.run([args.streams, 'decode', 'dts-' + mode, src, dst, *opts],
                              text=True, capture_output=True)
        if reject:
            self.assertEqual(proc.returncode, 1, proc.stderr)
            self.assertFalse(dst.exists())
            return
        self.assertEqual(proc.returncode, 0, proc.stderr)
        report, = rows(proc.stdout)
        data = dst.read_bytes()
        dst.unlink()
        self.assertEqual(len(data), report['channels'] * report['frames'] * 4)
        return report, data

    def source(self, units):
        report, data = self.decode(units, mode='core')
        return frames(data, report['channels'])

    def compare(self, units, expected, *, index=0, mask=3, ticks=512):
        opts = ('--presentation', str(index))
        report, data = self.decode(units, *opts)
        self.assertEqual(report['backend_profile'], 'native_exss_mix')
        self.assertEqual((report['presentation'], report['asset_index'], report['asset_mask']),
                         (index, (mask & -mask).bit_length() - 1, mask))
        self.assertEqual((report['sample_rate'], report['frames'], report['channels']),
                         (48000, ticks * len(units), len(expected[0])))
        decoded = frames(data, report['channels'])
        self.assertEqual(len(decoded), len(expected))
        for i, (actual, reference) in enumerate(zip(decoded, expected)):
            for ch, (value, want) in enumerate(zip(actual, reference)):
                self.assertAlmostEqual(value, want, delta=2e-7, msg=f'frame {i}, channel {ch}')
        if len(units) > 1:
            _, primed = self.decode(units, *opts, '--preroll', '1')
            self.assertEqual(primed, data[ticks * report['channels'] * 4:])
        return report

    def test_direct(self):
        # Secondary flag true scales the main audio. Both arms keep filter
        # history when the two assets swap physical order after each AU.
        a, b = self.source(self.cores), self.source(self.alt)
        expected = [tuple(x * max(0, min(1, 2 - i / 512)) + y for x, y in zip(u, v))
                    for i, (u, v) in enumerate(zip(a, b))]
        for external in (False, True):
            with self.subTest(external=external):
                units = direct_mix(self.cores, external)
                self.compare(units, expected)
                if external:
                    self.decode([units[0][len(self.cores[0]):]], '--presentation', '0', reject=True)
        # Secondary flag false applies the same control to the contributor.
        units = [mix_au((x, y), (None, Direct((49, 0), secondary=False)))
                 for x, y in zip(self.cores, self.alt)]
        self.compare(units, [(u[0] + v[0] * gain(-6) / 32768, u[1]) for u, v in zip(a, b)])

    def test_direct_speaker_order(self):
        # Per-output scales in the stream are FC, FL, FR, Ls, Rs, LFE.
        # The first configuration is stereo. The primary asset is 5.1.
        control = Direct((0, 0, 61, 55, 49, 31, 16, 11))
        units = [mix_au((x, y), (None, control), channels=(6, 2), layouts=(2, 15))
                 for x, y in zip(self.surround, self.cores)]
        main, extra = self.source(self.surround), self.source(self.cores)
        scales = [gain(db) / 32768 for db in (-3, -6, 0, -40, -15, -30)]
        expected = [tuple(x * g + y for x, g, y in zip(u, scales, v + (0, 0, 0, 0)))
                    for u, v in zip(main, extra)]
        report = self.compare(units, expected)
        self.assertEqual(report['speakers'], ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'])

    def test_primary_direct(self):
        main, extra = self.source(self.cores), self.source(self.alt)
        controls = (Direct((49, 0), secondary=False), Direct(61))
        units = [mix_au((x, y), controls) for x, y in zip(self.cores, self.alt)]
        self.compare(units, [(a[0] * gain(-6) / 32768 + b[0], b[1]) for a, b in zip(main, extra)])

        # A late first control starts at the previous, unscaled main gain.
        controls = (None, Direct(0, secondary=False), None)
        units = [mix_au((x, y), (c, Direct(61))) for x, y, c in zip(self.cores, self.alt, controls)]
        expected = []
        for i, (a, b) in enumerate(zip(main, extra)):
            g = ramp(32768, 0, max(0, min(512, i - 512))) / 32768
            expected.append(tuple(x * g + y for x, y in zip(a, b)))
        self.compare(units, expected)

    def test_separate_core_declarations(self):
        a, b, _ = self.cores
        descriptor = (bits((4, 0), (12, 1)), b'\x00')
        for ch, hz in [(1, 48000), (6, 48000), (2, 96000)]:
            with self.subTest(channels=ch, rate=hz):
                unit = a + mix_au((descriptor, b), (None, Direct(61)), channels=(ch, 2), rates=(hz, 48000))
                self.decode([unit], '--presentation', '0', reject=True)
                self.decode([unit], '--presentation', '1', mode='core', reject=True)

    def test_unmapped_stereo(self):
        # A type 000 supplementary signal has no standalone speaker
        # placement. Its matrix swaps the two coded channels.
        controls = (None, Matrix(0, ((0, 61), (49, 0))))
        units = [mix_au((x, y), controls, unmapped=(1,)) for x, y in zip(self.cores, self.alt)]
        self.compare(units, [(r * gain(-6) / 32768, l) for l, r in self.source(self.alt)])
        self.decode(units, '--presentation', '2', mode='core', reject=True)

    def test_matrix_update_and_inheritance(self):
        # A full gain row, asymmetric cross-feed, then a different sparse
        # map. AU 2 inherits the new map without another explicit update.
        controls = (Matrix((61, 49), ((61, 43), (0, 55))),
                    Matrix((16, 0), ((0, 49), (61, 0)), post=36), None)
        units = [mix_au((x, y), (None, c), order=(i % 2, 1 - i % 2))
                 for i, (x, y, c) in enumerate(zip(self.cores, self.alt, controls))]
        # C.5 uses D.11 row 36 (-42 dB), multiplied by the Q15 +45 dB gain.
        post = (gain(-42) * 5827066 + 512) // 1024
        expected = []
        for i, ((left, right), (l2, r2)) in enumerate(zip(self.source(self.cores), self.source(self.alt))):
            t = max(0, min(512, i - 512))
            g = ramp(1 << 20, post, t) / (1 << 35)
            expected.append(((left * ramp(32768, gain(-30), t) + l2 * ramp(32768, 0, t) +
                              r2 * ramp(0, 32768, t)) * g,
                             (right * ramp(gain(-6), 0, t) + l2 * ramp(gain(-9), gain(-6), t) +
                              r2 * ramp(gain(-3), 0, t)) * g))
        self.compare(units, expected)
        self.decode(units[2:], '--presentation', '0', reject=True)

    def test_matrix_surround(self):
        # Input L feeds R and LFE. Input R feeds C and Ls. Other main
        # channels pass through. Table 7-10 assigns C to the first bit.
        control = Matrix((0, 61, 61, 0, 61, 0), ((0, 0, 49, 0, 0, 55), (61, 0, 0, 16, 0, 0)))
        units = [mix_au((x, y), (None, control), channels=(6, 2), layouts=(15,))
                 for x, y in zip(self.surround, self.cores)]
        main, extra = self.source(self.surround), self.source(self.cores)
        expected = [(a[0], a[1] + l * gain(-6) / 32768, r, l * gain(-3) / 32768,
                     r * gain(-30) / 32768, a[5])
                    for a, (l, r) in zip(main, extra)]
        self.compare(units, expected)
        # Reverse the roles: the six rows now name the six input speakers.
        control = Matrix(0, ((61, 0), (0, 49), (0, 0), (0, 0), (16, 0), (0, 61)))
        units = [mix_au((x, y), (None, control), channels=(2, 6))
                 for x, y in zip(self.cores, self.surround)]
        self.compare(units, [(a[2] + a[5] * gain(-30) / 32768, a[0] * gain(-6) / 32768 + a[3])
                             for a in main])

    def test_stage_order_and_post_gain(self):
        # The third asset scales the whole preceding sum. Only the highest
        # active ID contributes post gain, regardless of descriptor order.
        third = self.cores[-1:] + self.cores[:-1]
        stages = (None, Matrix(49, ((61, 0), (0, 61)), post=18), Matrix(55, ((0, 61), (61, 0))))
        units = [mix_au(inputs, stages, masks=(1, 7), order=(2, 1, 0))
                 for inputs in zip(self.cores, self.alt, third)]
        expected = [tuple((x * gain(-6) / 32768 + y) * gain(-3) / 32768 + z
                          for x, y, z in zip(a, b, reversed(c)))
                    for a, b, c in zip(self.source(self.cores), self.source(self.alt), self.source(third))]
        self.compare(units, expected, index=1, mask=7)

    def test_lossless_and_high_resolution_sources(self):
        # Keep the MA asset's low-band Core history through a residual
        # in AU 2. The independent XLL input must never borrow that Core.
        main = hd(self.root / 'ma-stereo.dts').samples[:3]
        independent = (self.root / 'xll-stereo.dts').read_bytes()
        extra = asset(b'', kind=17, static=False, extra=split(independent)[1])
        _, right = self.decode((independent,) * 3, mode='xll')
        _, left = self.decode(main, mode='xll-core')
        units = []
        for i, (base, xll) in enumerate(map(split, main)):
            primary = asset(base, kind=21, static=False, extra=xll)
            units.append(mix_au((primary, extra), (None, Direct(61)), order=(i % 2, 1 - i % 2)))
        self.compare(units, [(l + a, r + b) for (l, r), (a, b) in zip(frames(left), frames(right))])

        # A 7.1 HRA bed with XXCH combines with the 2.0 commentary by role.
        main = hd(self.root / 'xxch-5.dts').samples
        _, reference = self.decode(main, mode='hra')
        for supplement, samples in ((self.cores, self.source(self.cores)), ((extra,) * 3, frames(right))):
            units = []
            for (base, xxch), aux in zip(map(split, main), supplement):
                primary = asset(base, kind=20, static=False, extra=xxch)
                units.append(mix_au((primary, aux), (None, Direct(61)), layouts=(0x84b,), channels=(8, 2)))
            expected = [(a[0] + l, a[1] + r, *a[2:]) for a, (l, r) in zip(frames(reference, 8), samples)]
            self.compare(units, expected)

    def test_express(self):
        path = self.root / 'express.dts'
        if not path.exists():
            self.skipTest('requires native LBR tables')
        primary = path.read_bytes()[:4096]
        alternate = wrap(tonal(2), groups=2)

        # Table 7-7 coding mode 2. Each input has a 36-byte outer header.
        def lbr(unit):
            payload = unit[36:]
            return bits((2, 0), (2, 2), (14, len(payload) - 1), (1, 1), (2, 0)), payload

        units = [mix_au((lbr(primary), lbr(alternate)), (None, Direct(49)), order=(i % 2, 1 - i % 2),
                        channels=(6, 2), layouts=(15,), ticks=4096) for i in range(3)]
        _, a = self.decode((primary,) * 3, mode='express')
        _, b = self.decode((alternate,) * 3, mode='express')
        expected = [tuple(x * gain(-6) / 32768 + y for x, y in zip(u, v + (0, 0, 0, 0)))
                    for u, v in zip(frames(a, 6), frames(b))]
        self.compare(units, expected, ticks=4096)

    def test_selection_and_damage(self):
        a, b, c = self.cores
        bad = bytearray(a)
        bad[9] |= 16  # Reserved Core header bit, outside the directory CRC.
        mixed = mix_au((bad, b, c), (None, None, Direct(61)), masks=(6, 1))
        self.compare((mixed,), [tuple(x + y for x, y in zip(u, v))
                                for u, v in zip(self.source([b]), self.source([c]))], mask=6)
        valid = mix_au((a, b), (None, Direct(61)))
        self.decode([valid], '--presentation', '0', mode='core', reject=True)
        self.decode([mix_au((a, b), (None, None))], '--presentation', '0', reject=True)
        packet = multiplex((asset(a), asset(b)), order=(0, 1), masks=(3,), links=(0,))
        self.decode([packet], '--presentation', '0', reject=True)
        matrix = Matrix(61, ((61, 0), (0, 61)))
        update = mix_au((a, b), (None, matrix))
        wrong_layout = mix_au((a, b), (None, None), layouts=(15,))
        secondaries = mix_au((a, b, c), (None, Direct(61), Direct(61)), masks=(7,))
        with self.subTest(case='inherited matrix after speaker change'):
            self.decode([update, wrong_layout], '--presentation', '0', reject=True)
        with self.subTest(case='multiple secondaries'):
            self.decode([secondaries], '--presentation', '0', reject=True)
        for bad_case, sample in [
                ('damaged supplementary', mix_au((a, bad), (None, Direct(61)))),
                ('changed mask', mix_au((a, b, c), (None, None, Direct(61)), masks=(5,))),
                ('external', mix_au((a, b), (None, Matrix(61, matrix.rows, external=True)))),
                ('DRC', mix_au((a, b), (None, Matrix(61, matrix.rows, limit=1)))),
                ('gain', mix_au((a, b), (None, Direct(62)))),
                ('matrix', mix_au((a, b), (None, Matrix(61, ((61, 0), (0, 63)))))),
                ('post', mix_au((a, b), (None, Matrix(61, matrix.rows, post=61))))]:
            with self.subTest(case=bad_case):
                self.decode([valid, sample], '--presentation', '0', reject=True)

    def test_external_primary_isolation(self):
        a, b, _ = self.cores
        mixed = mix_au((a, b), (None, Direct(61)), order=(1,), masks=(3,))
        self.decode([a + mixed], mode='core', reject=True)
        # Damage the inner sync of the sole physical asset, beyond the
        # directory CRC. Programme 1 accesses the separate Core only.
        damaged = bytearray(mix_au((a, b), (None, Direct(61)), order=(1,), masks=(3, 1)))
        damaged[-len(b)] ^= 1
        self.decode([a + damaged], '--presentation', '0', reject=True)
        _, selected = self.decode([a + damaged], '--presentation', '1', mode='core')
        self.assertEqual(selected, self.decode([a], mode='core')[1])

    def test_compatible_transport(self):
        # A compressed receiver gets the declared Core of each programme.
        # PCM gain changes affect neither selected payload.
        src = self.root / 'paired.dts'
        src.write_bytes(b''.join(a + mix_au((a, b), (None, Direct(0)), order=(1,),
                                            masks=(3, 3), links=(0, 1))
                                 for a, b in zip(self.cores, self.alt)))
        for index, units in enumerate((self.cores, self.alt)):
            ref = self.root / f'core-{index}.dts'
            ref.write_bytes(b''.join(units))
            expected, actual = ref.with_suffix('.iec'), ref.with_suffix('.selected')
            subprocess.run([args.streams, 'pack', 'dts', ref, expected], check=True, capture_output=True)
            subprocess.run([args.streams, 'pack', 'dts-compatible', src, actual, '--presentation', str(index)],
                           check=True, capture_output=True)
            self.assertEqual(actual.read_bytes(), expected.read_bytes())

    def check_track(self, src, index, want, rate=48000, mask=3):
        option = '--dts-native-mix'
        row = rows(subprocess.check_output([args.cli, 'tracks', src], text=True))[index]
        self.assertTrue(row['codec_supported'] and row['dts_presentation_required'], row)
        first = row['dts_presentations'][0]
        self.assertTrue(first['codec_supported'], first)
        self.assertEqual((first['asset_index'], first['asset_mask'], first['dts_profile_option'],
                          first['sample_rate'], first['channels']),
                         ((mask & -mask).bit_length() - 1, mask, option, rate, 2))
        opts = ('--stream', str(index), option, '--presentation', '0')
        report = rows(subprocess.check_output([args.cli, 'inspect', src, *opts], text=True))
        self.assertEqual([r['exss_asset_mask'] for r in report if r['type'] == 'frame'], [mask] * 3)
        dst, cuts = self.root / 'mixed.wav', self.root / 'reads.txt'
        cmd = [args.cli, 'render', src, *opts, '--target', '2.0', '--overwrite', '-o', dst]
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
        self.assertTrue(frames(wav_payload(dst)) == frames(want), 'unexpected mixed PCM after time edits')
        factor = rate // 48000
        reads = ((1040 * factor, 81), (477 * factor, 209 * factor), (0, 17), (477 * factor, 209 * factor))
        cuts.write_text(''.join(f'{a} {n}\n' for a, n in reads), encoding='ascii')
        subprocess.run([*cmd, '--ranges', cuts, '--interval', str(512 * factor)], check=True, stdout=subprocess.DEVNULL)
        self.assertTrue(frames(wav_payload(dst)) == frames(b''.join(clip(want, a, a + n, 2) for a, n in reads)),
                        'mixed PCM differs from the requested ranges')

    def test_containers(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        edits = ((35, 660), (982, 534))
        for kind in ('mkv', 'mp4', 'fragmented', 'separate', 'described'):
            with self.subTest(kind=kind):
                external = kind in ('separate', 'described')
                units = direct_mix(self.cores, external, kind == 'described')
                _, pcm = self.decode(units, '--presentation', '0')
                if kind == 'mkv':
                    data = matroska_tracks([mkv_entry(2)], [(1, 0, units, 5_000_000, 'ebml', 32)])
                    index, windows = 0, [(0, 1296)]
                else:
                    flags = (1 << 25 | 2 << 18 | 192 << 4) if external else (19 << 25 | 31 << 18)
                    ddts = pack('>IIIBIHB', 48000, 0, 0, 24, flags, 2, 0x80)
                    track = Track(units, 512, 48000, ddts, 48000, edits, fourcc=b'dtsh')
                    data, _ = movie(pcm_track(), track, movie_clock=48000, fragmented=kind == 'fragmented',
                                    fragment_size=2)
                    index, windows = 1, [(a, a + n) for a, n in edits]
                src = self.root / ('mix.mkv' if kind == 'mkv' else 'mix.mp4')
                src.write_bytes(data)
                want = b''.join(clip(pcm, a, b, 2) for a, b in windows)
                self.check_track(src, index, want)

    def test_high_rate_movie(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        # The first, inactive asset governs ddts. The selected assets
        # have a faster PCM clock, including at cuts and seek boundaries.
        edits = ((35, 660), (982, 534))
        ddts = pack('>IIIBIHB', 48000, 0, 0, 24, 19 << 25 | 31 << 18, 2, 0x80)
        for rate in (96000, 192000):
            with self.subTest(rate=rate):
                ma = hd(self.root / f'ma-{rate}.dts').samples
                _, pcm = self.decode(ma, mode='xll-core')
                units = []
                for primary, (base, xll) in zip(self.cores, map(split, ma)):
                    lossless = asset(base, kind=21, static=False, extra=xll)
                    units.append(mix_au((primary, lossless, lossless), (None, None, Direct(0)),
                                        masks=(6, 1), rates=(48000, rate, rate)))
                track = Track(tuple(units), 512, 48000, ddts, 48000, edits, fourcc=b'dtsh')
                src = self.root / 'high.mp4'
                src.write_bytes(movie(track, movie_clock=48000, fragmented=rate == 192000, fragment_size=2)[0])
                factor = rate // 48000
                want = b''.join(clip(pcm, a * factor, (a + n) * factor, 2) for a, n in edits)
                self.check_track(src, 0, want, rate, mask=6)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
