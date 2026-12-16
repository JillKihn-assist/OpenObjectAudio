# SPDX-License-Identifier: Apache-2.0
"""DTS-HD XLL replacement groups within independently scheduled ExSS assets."""
import argparse
from pathlib import Path
from struct import pack
import subprocess
import tempfile
import unittest

from cli_tests import wav_payload
from dts_mp4_cli import rows
from dts_standalone_xll_cli import standalone
from fixtures.dts_mix import Direct, mix_au, xll_parts


class MixSets(unittest.TestCase):
    def test_selected_versions(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True)
            path = root / 'xll-alternates.dts'
            source = standalone(path, 2).samples
            directory = rows(subprocess.check_output([args.streams, 'inspect', 'dts', path], text=True))
            sets = [row['assets'][0] for row in directory]
            self.assertEqual([(s['xll_channel_sets'], s['xll_inactive_sets']) for s in sets],
                             [(2, 2), (2, 1), (2, 1), (2, 2)])
            # Asset 1 selects a different sequence and delivers each sync
            # one AU early. Swap physical asset order on every interval.
            primary = xll_parts(source, kind=17, buffered=False)
            extra = xll_parts(source[1:] + source[:1], kind=17)
            units = [mix_au(pair, (None, Direct(61)), order=(i % 2, 1 - i % 2))
                     for i, pair in enumerate(zip(primary, extra))]
            src, dst = root / 'program.dts', root / 'program.f32'
            src.write_bytes(b''.join(units))
            command = [args.streams, 'decode', 'dts-mix', src, dst, '--presentation', '0']
            report, = rows(subprocess.check_output(command, text=True))
            self.assertEqual((report['asset_mask'], report['frames'], report['channels']), (3, 2048, 2))
            self.assertEqual(report['exss_xll']['muted_mask'], 2)
            # A signed ramp identifies both versions of each channel. The
            # waiting asset has no contribution in the first interval.
            expected = bytearray()
            for a, b in ((0, None), (2, 2), (2, 0), (0, 0)):
                for i in range(512):
                    for c in (1, 2):
                        sample = (a + c) * 1301 + i
                        if b is not None:
                            sample += (b + c) * 1301 + i
                        expected.extend(pack('<f', (-sample if i % 2 else sample) / (1 << 23)))
            self.assertTrue(dst.read_bytes() == expected)
            dst.unlink()
            subprocess.run([*command, '--preroll', '1'], check=True, capture_output=True)
            self.assertTrue(dst.read_bytes() == expected[512 * 8:])
            if args.cli:
                schedule, out = root / 'cuts.txt', root / 'out.wav'
                cuts = ((1528, 17), (501, 39), (1022, 31))
                schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
                subprocess.run([args.cli, 'render', src, '--dts-native-mix', '--presentation', '0',
                                '--target', '2.0', '--ranges', schedule, '--interval', '256', '-o', out],
                               check=True, stdout=subprocess.DEVNULL)
                self.assertEqual(wav_payload(out), b''.join(expected[8*a:8*(a+n)] for a, n in cuts))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
