# SPDX-License-Identifier: Apache-2.0
"""DTS-HD programme clocks, compatible Core links and indexed AUPR-HDR boundaries."""
import argparse
from array import array
from itertools import chain, product
from pathlib import Path
from struct import iter_unpack
import subprocess
import tempfile
import unittest

from cli_tests import wav_payload
from dts_exss_chain import substream
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from fixtures.dts_embedded import asset, core_parts, multiplex, split
from fixtures.dts_hd_file import aupr, programmes
from fixtures.dts_mix import Direct, mix_au, xll_parts
from fixtures.mix_resample import resample


class ProgrammeEdges(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='ooa-hd-edges-')
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.core = hd(cls.root / 'core-varying.dts').samples
        cls.ma = hd(cls.root / 'ma-96000.dts').samples
        cls.src = cls.root / 'programmes.dtshd'

    def coded(self, source, mode, *options):
        if isinstance(source, bytes):
            raw = self.root / 'reference.dts'
            raw.write_bytes(source)
            source = raw
        dst = self.root / 'coded.bin'
        action = 'pack' if mode in ('dts', 'dts-compatible') else 'decode'
        report, = rows(subprocess.check_output([args.streams, action, mode, source, dst, *options], text=True))
        data = dst.read_bytes()
        dst.unlink()
        self.assertTrue(any(data), f'empty {mode} output')
        return report, data

    def tracks(self):
        track, = rows(subprocess.check_output([args.cli, 'tracks', self.src], text=True))
        return track['dts_presentations']

    def render(self, index, expected, *options, target='2.0'):
        dst = self.root / 'out.wav'
        subprocess.run([args.cli, 'render', self.src, '--presentation', str(index), *options,
                        '--target', target, '--overwrite', '-o', dst], check=True, stdout=subprocess.DEVNULL)
        actual = wav_payload(dst)
        self.assertTrue(any(actual) and actual == expected, f'wrong presentation {index} audio or timeline')
        return rows(dst.with_suffix('.wav.jsonl').read_text(encoding='utf-8'))[0]

    def mixed_units(self):
        # P1 mixes both, but designates the MA asset as its compatible Core.
        # P0 and P3 share a single signal and have different edit windows.
        return [mix_au(pair, (None, Direct(61)), rates=(48000, 96000), masks=(1, 3, 2, 1),
                       links=(0, 1, 1, 0), drc=(103, None), order=(i % 2, 1 - i % 2))
                for i, pair in enumerate(zip(self.core, xll_parts(self.ma, buffered=False)))]

    def test_mixed_programme_clocks(self):
        timing = ((48000, 31, 1179), (96000, 537, 1901), (96000, 221, 2403), (48000, 513, 944))
        headers = [aupr(i, 3, rate, 512 * rate // 48000, delay, length)
                   for i, (rate, delay, length) in enumerate(timing)]
        data = b''.join(self.mixed_units())
        self.src.write_bytes(programmes(data, [headers[i] for i in (2, 0, 3, 1)], before=2)[0])

        # Independent single-asset decodes and whole-stream FIR. Round the
        # converted MA to float32 before adding it to the primary.
        _, low = self.coded(b''.join(self.core), 'dts-core')
        _, high = self.coded(b''.join(self.ma), 'dts-xll-core')
        down = resample(iter_unpack('<ff', high), 96000, 48000)
        extra = array('f', chain.from_iterable(down))

        def mix(percent):
            # D.4 code 103 attenuates the Core by 6 dB at full DRC.
            gain = 10 ** (-6 * percent / 2000)
            return array('f', (x * gain + y for x, y in zip(array('f', low), extra))).tobytes()

        low_iec = self.coded(b''.join(self.core), 'dts')[1]
        high_core = b''.join(split(au)[0] for au in self.ma)
        high_iec = self.coded(high_core, 'dts')[1]
        self.assertTrue(low_iec != high_iec)
        tracks = self.tracks() if args.cli else None
        for i, (mode, pcm, carrier) in enumerate((('core', low, low_iec), ('mix', mix(100), high_iec),
                                                 ('xll-core', high, high_iec), ('core', low, low_iec))):
            with self.subTest(presentation=i):
                select = ('--presentation', str(i))
                info, actual = self.coded(self.src, 'dts-' + mode, *select)
                rate, delay, length = timing[i]
                output = 96000 if mode == 'xll-core' else 48000
                self.assertEqual((info['presentation'], info['sample_rate']), (i, output))
                self.assertTrue(array('f', actual) == array('f', pcm), 'coded PCM differs from source')
                transport, packed = self.coded(self.src, 'dts-compatible', *select)
                self.assertEqual(transport['core_presentation'], i)
                self.assertTrue(packed == carrier, 'wrong compatible Core')
                if args.cli:
                    row = tracks[i]
                    flag = '--dts-native-' + mode
                    self.assertEqual((row['presentation'], row['container_sample_rate'], row['sample_rate'],
                                      row['encoder_delay'], row['original_samples'], row['dts_profile_option']),
                                     (i, rate, output, delay, length, flag))
                    # Round each endpoint up independently on the output grid.
                    begin, end = ((n * output + rate - 1) // rate for n in (delay, delay + length))
                    header = self.render(i, clip(actual, begin, end, 2))
                    self.assertEqual((header['presentation'], header['container_sample_rate'],
                                      header['sample_rate']), (i, rate, output))
        if args.cli:
            cut = clip(mix(37), 269, 1219, 2)
            for flags in ((), ('--dts-native-mix',)):
                self.render(1, cut, *flags, '--dts-mix-drc', '37')
            # P2 can also render its compatible Core on a 48 kHz grid.
            core = self.coded(high_core, 'dts-core')[1]
            self.render(2, clip(core, 111, 1312, 2), '--dts-native-core')
            for flags in (('--dts-mix-drc', '37'), ('--dts-start-at-xll',)):
                failed = subprocess.run([args.cli, 'inspect', self.src, '--presentation', '0', *flags],
                                        capture_output=True)
                self.assertEqual(failed.returncode, 2, failed.stderr)

    def test_external_primary_clock(self):
        # P0 uses only the 96 kHz MA asset. P1 also requires the separate
        # 48 kHz Core as asset zero, despite having the same maximum rate.
        pairs = list(zip(self.core, xll_parts(self.ma, buffered=False)))
        headers = [aupr(i, len(pairs), 96000, 1024, 0, 1024 * len(pairs)) for i in range(2)]

        def layer(pair, order):
            return mix_au(pair, (None, Direct(61)), order=order, masks=(2, 3), rates=(48000, 96000))

        embedded = b''.join(layer(pair, (0, 1)) for pair in pairs)
        units = [pair[0] + layer(pair, (1,)) for pair in pairs]
        self.src.write_bytes(programmes(b''.join(units), headers, flags=24)[0])
        options = ('dts-mix', '--presentation', '1')
        info, mixed = self.coded(self.src, *options)
        self.assertEqual((info['sample_rate'], info['frames']), (48000, 512 * len(pairs)))
        self.assertTrue(mixed == self.coded(embedded, *options)[1])
        _, voice = self.coded(self.src, 'dts-xll-core', '--presentation', '0')
        self.assertTrue(voice == self.coded(b''.join(self.ma), 'dts-xll-core')[1])

        # Remove only the second AU's primary. Selecting the independent
        # voice still requires a valid clock for every declared programme.
        units[1] = units[1][len(self.core[1]):]
        data, base = programmes(b''.join(units), headers, flags=24)
        self.src.write_bytes(data)
        dst = self.root / 'partial.f32'
        p = subprocess.run([args.streams, 'decode', 'dts-xll-core', self.src, dst, '--presentation', '0'],
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertRegex(p.stderr, fr'byte {base + len(units[0])}:')
        self.assertFalse(dst.exists())

    def test_eight_programmes_in_two_layers(self):
        # One asset in ExSS 0 and seven in ExSS 1. Programme 7 selects
        # local ID 6 (logical ID 14) even as the descriptor order rotates.
        voices = list(product(self.core[:2], repeat=3))
        masks = ((1, 0),) + tuple((0, 1 << i) for i in range(7))
        links = (0, *range(8, 15))
        units = []
        for i, inputs in enumerate(zip(*voices)):
            lower = mix_au(inputs[:1], (None,), masks=(1,), links=(0,))
            order = tuple((i + j) % 7 for j in range(7))
            units.append(lower + substream(inputs[1:], (None,) * 7, *masks, links=links, order=order))
        headers = [aupr(i, 3, 48000, 512, 7 + 37 * i, 1091) for i in reversed(range(8))]
        self.src.write_bytes(programmes(b''.join(units), headers, before=3, exss=2)[0])
        for i, voice in enumerate(voices):
            info, pcm = self.coded(self.src, 'dts-core', '--presentation', str(i))
            self.assertEqual((info['presentation'], info['asset_index']), (i, links[i]))
            self.assertTrue(pcm == self.coded(b''.join(voice), 'dts-core')[1], f'wrong asset for programme {i}')
            if i == 7 and args.cli:
                self.render(i, clip(pcm, 266, 1357, 2), '--dts-native-core')
        selected = self.coded(self.src, 'dts-compatible', '--presentation', '7')[1]
        self.assertTrue(selected == self.coded(b''.join(voices[7]), 'dts')[1])
        if args.cli:
            self.assertEqual([p['presentation'] for p in self.tracks()], list(range(8)))

    def test_split_dual_mono(self):
        # The first fragment has just the sync word. The next declares
        # AMODE 1, with the same independent A/B signals as the stereo source.
        original = self.root / 'core-span-1024.dts'
        dual = [c[:8] + bytes([(c[8] & 0x3f) | 0x40]) + c[9:] for c in hd(original).samples]
        parts = [p for c in dual for p in core_parts(c, 2, cuts=(4,), speaker_mask=False)]
        normal = self.core * 2
        units = [multiplex((p, asset(c)), order=(i % 2, 1 - i % 2), masks=(1, 2), links=(0, 1))
                 for i, (p, c) in enumerate(zip(parts, normal))]
        headers = [aupr(0, 6, 48000, 512, 23, 2305, groups=1), aupr(1, 6, 48000, 512, 171, 1690)]
        self.src.write_bytes(programmes(b''.join(units), headers)[0])
        reference = array('f', self.coded(original, 'dts-core')[1])
        options = ['--dts-native-mono-a', '--dts-native-mono-b']
        for channel, option in enumerate(options):
            info, pcm = self.coded(self.src, ('dts-mono-a', 'dts-mono-b')[channel], '--presentation', '0')
            self.assertEqual((info['speakers'], info['core_frames']), (['FC'], 3))
            self.assertTrue(array('f', pcm) == reference[channel::2])
            if args.cli:
                expected = array('f', [0]) * (2305 * 6)
                expected[2::6] = reference[channel::2][23:2328]
                self.render(0, expected.tobytes(), option, target='5.1')
        if args.cli:
            first, second = self.tracks()
            self.assertEqual((first['channels'], first['dts_mono_options']), (1, options))
            self.assertNotIn('dts_profile_option', first)
            self.assertEqual((second['channels'], second['dts_profile_option']), (2, '--dts-native-core'))
            failed = subprocess.run([args.cli, 'inspect', self.src, '--presentation', '0'], capture_output=True)
            self.assertEqual(failed.returncode, 2, failed.stderr)
            self.render(1, clip(self.coded(b''.join(normal), 'dts-core')[1], 171, 1861, 2))

    def test_shared_xll_wait(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        # P0 is independent. P1 trims the MA wait exactly, P2 exposes
        # one sample of it, and P3 ends before the first lossless sample.
        units = [mix_au(pair, (None, None), masks=(1, 2, 2, 2), rates=(48000, 96000))
                 for pair in zip(self.core, xll_parts(self.ma))]
        headers = [aupr(0, 3, 48000, 512, 0, 1200), aupr(1, 3, 96000, 1024, 1024, 1801),
                   aupr(2, 3, 96000, 1024, 1023, 1407), aupr(3, 3, 96000, 1024, 0, 1024)]
        self.src.write_bytes(programmes(b''.join(units), headers[::-1], before=1)[0])
        start = '--dts-start-at-xll'
        tracks = self.tracks()
        self.assertEqual([p['codec_supported'] for p in tracks], [True, True, True, False])
        self.assertEqual([p.get('dts_start_option') for p in tracks], [None, None, start, None])
        _, high = self.coded(b''.join(self.ma), 'dts-xll-core')
        self.render(0, clip(self.coded(b''.join(self.core), 'dts-core')[1], 0, 1200, 2))
        self.render(1, clip(high, 1024, 2825, 2))
        for i, flags in ((2, ()), (3, (start,))):
            failed = subprocess.run([args.cli, 'inspect', self.src, '--presentation', str(i), *flags],
                                    capture_output=True)
            self.assertEqual(failed.returncode, 1, failed.stderr)
        for flags in ((), ('--dts-native-xll-core',)):
            self.render(2, clip(high, 1024, 2430, 2), *flags, start)

    def test_late_directory_change(self):
        # The final AU changes the rate of P2 only. P0 is still decodable,
        # but the declared presentation clocks cover the entire file.
        units = self.mixed_units()
        units[-1] = mix_au((self.core[-1], xll_parts(self.ma, buffered=False)[-1]), (None, Direct(61)),
                           rates=(48000, 96000), masks=(1, 3, 1, 1), links=(0, 1, 0, 0))
        headers = [aupr(i, 3, rate, rate // 48000 * 512, 0, 990)
                   for i, rate in enumerate((48000, 96000, 96000, 48000))]
        data, base = programmes(b''.join(units), headers)
        self.src.write_bytes(data)
        offset = base + sum(map(len, units[:-1]))
        dst = self.root / 'partial.wav'
        commands = [(args.streams, 'pack', 'dts-compatible', self.src, dst),
                    (args.streams, 'decode', 'dts-core', self.src, dst)]
        if args.cli:
            commands.append((args.cli, 'render', self.src, '--target', '2.0', '-o', dst))
        for command in commands:
            with self.subTest(command=command[1]):
                p = subprocess.run([*command, '--presentation', '0'], capture_output=True, text=True)
                self.assertEqual(p.returncode, 1, p.stderr)
                self.assertFalse(dst.exists())
                self.assertFalse(dst.with_suffix('.wav.jsonl').exists())
                if command[0] == args.streams:
                    self.assertRegex(p.stderr, fr'byte {offset}:')

    def test_inconsistent_headers(self):
        data = b''.join(self.mixed_units())
        a, b, c, d = (aupr(i, 3, rate, rate // 48000 * 512, 0, 990)
                      for i, rate in enumerate((48000, 96000, 96000, 48000)))
        for case, headers, count in (
                ('zero', (), 0), ('over limit', (a, b, c, d), 9),
                ('missing', (a, b, d), 4), ('duplicate', (a, b, b, d), 4),
                ('index outside directory', (a, b, c, aupr(4, 3, 48000, 512, 0, 990)), 4),
                ('fewer than ExSS', (a, b, c), 3),
                ('inconsistent counts', (a, b, c, aupr(3, 4, 48000, 512, 0, 990)), 4),
                ('wrong Max_Fs', (a, aupr(1, 3, 48000, 512, 0, 990), c, d), 4),
                ('wrong interval', (a, b, aupr(2, 3, 96000, 512, 0, 990), d), 4)):
            with self.subTest(case=case):
                self.src.write_bytes(programmes(data, headers, count=count, before=1)[0])
                p = subprocess.run([args.streams, 'inspect', 'dts', self.src], capture_output=True)
                self.assertEqual(p.returncode, 1, p.stderr)
                if count not in range(1, 9):
                    # The declared count fails at DTSHDHDR + 12, before AUPR lookup.
                    self.assertRegex(p.stderr, rb'byte 28:')
                if args.cli:
                    p = subprocess.run([args.cli, 'inspect', self.src, '--presentation', '0'], capture_output=True)
                    self.assertEqual(p.returncode, 1, p.stderr)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
