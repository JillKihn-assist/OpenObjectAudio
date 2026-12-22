# SPDX-License-Identifier: Apache-2.0
"""DTS-HD file selection across independent ExSS assets and presentation clocks."""
import argparse
from itertools import accumulate
import json
from pathlib import Path
from struct import unpack_from
import subprocess
import tempfile
import unittest

from cli_tests import wav_payload
from dts_express import embedded_unit
from dts_express_container import OPTION, STEREO
from dts_express_presentations import programme_units, reordered
from dts_exss_presentations import ASSETS, IDS
from dts_mp4_cli import clip, rows
from fixtures.dts_embedded import multiplex
from fixtures.dts_hd_file import aupr, programmes
from fixtures.dts_lbr_residual import chunk


# Presentation order: XLL 96, fixed heights, MA 192, Core, HRA.
# Delay and original length are samples on each presentation's own clock.
WINDOWS = ((137, 2671), (211, 1201), (1031, 4917), (67, 1243), (317, 1093))


class Programmes(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        # Rotate physical asset order at every AU. The first two timing
        # headers precede STRMDATA, three follow it, all out of ID order.
        wire = (4, 0, 2, 1, 3)
        assets = zip(*(spec.encode(cls.root) for spec in ASSETS))
        masks = tuple(1 << key for key in IDS)
        links = tuple(None if ASSETS[key].kind == 17 else key for key in IDS)
        units = tuple(multiplex(parts, order=wire[i:] + wire[:i], masks=masks, links=links)
                      for i, parts in enumerate(assets))
        headers = []
        for i in (4, 2, 0, 3, 1):
            spec = ASSETS[IDS[i]]
            headers.append(aupr(i, len(units), spec.rate, 512 * spec.rate // 48000, *WINDOWS[i],
                                groups=2 if spec.channels == 2 else 0x84b, flags=4 if spec.kind in (17, 21) else 0))
        data, base = programmes(b''.join(units), headers, before=2)
        cls.src = cls.root / 'programmes.dtshd'
        cls.src.write_bytes(data)
        cls.spans = list(zip(accumulate(map(len, units), initial=base), map(len, units)))

    def invoke(self, *cmd):
        p = subprocess.run(cmd, text=True, capture_output=True)
        self.assertEqual(p.returncode, 0, (cmd, p.stderr))
        return rows(p.stdout)

    def test_coded_audio(self):
        directory = self.invoke(args.streams, 'inspect', 'dts', self.src)
        self.assertEqual([(r['offset'], r['bytes']) for r in directory], self.spans)
        for row in directory:
            self.assertEqual([p['asset_mask'] for p in row['presentations']], [1 << key for key in IDS])
        for i, key in enumerate(IDS):
            spec = ASSETS[key]
            with self.subTest(mode=spec.mode):
                cmd = (args.streams, 'decode', 'dts-' + spec.mode)
                raw, selected = self.root / f'{key}.raw', self.root / f'{key}.selected'
                original, = self.invoke(*cmd, self.root / (spec.name + '.dts'), raw)
                actual, = self.invoke(*cmd, self.src, selected, '--presentation', str(i))
                self.assertEqual(actual, dict(original, presentation=i, asset_index=key))
                self.assertTrue(selected.read_bytes() == raw.read_bytes(), 'coded PCM changed after selection')

    def test_express_checksum_offset(self):
        if not (self.root / 'express.dts').exists():
            self.skipTest('requires native LBR tables')
        # The selected stereo payload follows a valid surround asset.
        # Its original 36-byte standalone ExSS header is no longer present.
        stereo, surround = programme_units()
        damaged = stereo[:-1] + bytes([stereo[-1] ^ 1])
        raw = b''.join(reordered((damaged, surround)))
        headers = [aupr(i, 3, 48000, 4096, 0, 12288, groups) for i, groups in enumerate((15, 2))]
        data, base = programmes(raw, headers, before=1)
        src, dst = self.root / 'checksum.dtshd', self.root / 'bad.f32'
        src.write_bytes(data)
        expected = base + raw.index(damaged[36:])
        for opts in ((), ('--preroll', '1')):
            with self.subTest(preroll=bool(opts)):
                cmd = (args.streams, 'decode', 'dts-express', src, dst, '--presentation', '1', *opts)
                p = subprocess.run(cmd, text=True, capture_output=True)
                self.assertEqual(p.returncode, 1, p.stderr)
                self.assertEqual(p.stderr.strip(), f'byte {expected}: invalid_dts_lbr_checksum')
                self.assertFalse(dst.exists())

        if args.cli:
            for profile in ((), (OPTION,)):
                p = subprocess.run([args.cli, 'inspect', src, '--presentation', '1', *profile],
                                   text=True, capture_output=True)
                self.assertEqual(p.returncode, 1, p.stderr)
                error = json.loads(p.stderr.splitlines()[0])
                self.assertEqual((error['byte'], error['au'], error['message']),
                                 (expected, 0, 'invalid_dts_lbr_checksum'))

    def render(self, path, rate, *options):
        dst = self.root / 'programme.wav'
        self.invoke(args.cli, 'render', path, *options, '--target', '2.0', '--adapt-bed', '--overwrite', '-o', dst)
        wave = dst.read_bytes()
        self.assertEqual(unpack_from('<HI', wave, wave.index(b'fmt ') + 10), (2, rate))
        return wav_payload(dst)

    def test_express_stereo_only(self):
        if not args.cli or not (self.root / 'express.dts').exists():
            self.skipTest('requires file CLI and native LBR tables')
        # Programme 0 has an independently usable embedded pair. Its
        # original surround layer contains an unsupported residual chunk.
        stereo, _ = programme_units()
        mix = embedded_unit(surround=chunk(81, '0' * 8))
        units = reordered((stereo, mix))
        headers = [aupr(1, 3, 48000, 4096, 17, 11000), aupr(0, 3, 48000, 4096, 191, 10001, 15)]
        src = self.root / 'embedded.dtshd'
        src.write_bytes(programmes(b''.join(units), headers, before=1)[0])
        track, = self.invoke(args.cli, 'tracks', src)
        first, second = track['dts_presentations']
        self.assertEqual((first['channels'], first['dts_profile_option'], second['dts_profile_option']),
                         (2, STEREO, OPTION))
        select = ('--presentation', '0')
        p = subprocess.run([args.cli, 'inspect', src, OPTION, *select], capture_output=True)
        self.assertEqual(p.returncode, 1, p.stderr)
        explicit = self.invoke(args.cli, 'inspect', src, STEREO, *select)
        self.assertEqual(self.invoke(args.cli, 'inspect', src, *select), explicit)
        expected = self.render(src, 48000, STEREO, *select)
        self.assertTrue(any(expected) and len(expected) == 10001 * 8)
        self.assertTrue(self.render(src, 48000, *select) == expected)

    def test_selection_and_edits(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        track, = self.invoke(args.cli, 'tracks', self.src)
        self.assertTrue(track['codec_supported'] and track['dts_presentation_required'])
        self.assertEqual((track['stream'], track['sample_rate'], track['channels']), (0, None, None))
        entries = track['dts_presentations']
        self.assertEqual(len(entries), len(IDS))
        self.assertEqual(self.invoke(args.cli, 'programmes', self.src),
                         [dict(entry, type='programme', stream=0) for entry in entries])
        for i, key in enumerate(IDS):
            spec = ASSETS[key]
            rate = spec.rate
            block = 512 * rate // 48000
            delay, length = WINDOWS[i]
            select = ('--presentation', str(i))
            with self.subTest(mode=spec.mode):
                fields = dict(presentation=i, sample_rate=rate, container_sample_rate=rate,
                              encoder_delay=delay, original_samples=length)
                expected = dict(fields, codec_supported=True, dts_profile_option=spec.option,
                                channels=12 if spec.mode == 'fixed-heights' else spec.channels)
                self.assertEqual({k: entries[i][k] for k in expected}, expected)
                info, *frames, _ = self.invoke(args.cli, 'inspect', self.src, *select)
                self.assertEqual({k: info[k] for k in fields}, fields)
                self.assertEqual([(f['exss_asset'], f['source_byte'], f['access_unit_bytes'],
                                   f['start_sample'], f['sample_count']) for f in frames],
                                 [(key, pos, size, j * block, block) for j, (pos, size) in enumerate(self.spans)])
                full = self.render(self.root / (spec.name + '.dts'), rate, spec.option)
                active = clip(full, delay, delay + length, 2)
                self.assertTrue(any(active) and len(active) == length * 8)
                self.assertTrue(self.render(self.src, rate, *select) == active, 'wrong presentation window')
                # Jump backwards over a coded AU boundary, then repeat the read.
                cuts = ((length - 1, 1), (block - delay - 9, 37), (0, 43), (block - delay - 9, 37))
                schedule = self.root / 'ranges.txt'
                schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
                pcm = self.render(self.src, rate, spec.option, *select, '--ranges', schedule, '--interval', '256')
                self.assertTrue(pcm == b''.join(clip(active, a, a + n, 2) for a, n in cuts))

    def test_selection_required(self):
        dst = self.root / 'invalid.f32'
        for opts in ((), ('--presentation', str(len(IDS)))):
            with self.subTest(selection=opts):
                p = subprocess.run([args.streams, 'decode', 'dts-core', self.src, dst, *opts], capture_output=True)
                self.assertEqual(p.returncode, 1, p.stderr)
                self.assertFalse(dst.exists())
                if args.cli:
                    p = subprocess.run([args.cli, 'inspect', self.src, *opts], text=True, capture_output=True)
                    self.assertIn(p.returncode, (1, 2), p.stderr)
                    if not opts:
                        self.assertIn('--presentation', p.stderr)
        if args.cli:
            for opts in (('--stream', '1', '--presentation', '0'), ('--presentation', '4294967295')):
                p = subprocess.run([args.cli, 'inspect', self.src, *opts], capture_output=True)
                self.assertEqual(p.returncode, 2, p.stderr)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
