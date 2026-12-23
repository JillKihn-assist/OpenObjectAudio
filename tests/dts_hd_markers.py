# SPDX-License-Identifier: Apache-2.0
"""DTS-HD BRANCHPT branch points and AUPRINFO names, ATSC A/103 Annex E Tables E.13 and E.20."""
import argparse
import json
from pathlib import Path
from struct import pack
import subprocess
import tempfile
import unittest

from fixtures.dts_hd_file import aupr, chunk, programmes


def aligned(tag, payload):
    # Every chunk size is a whole number of DWORDs (E.2.1).
    return chunk(tag, payload + bytes(-len(payload) % 4))


def branch_points(frames, width=3, count=None):
    table = b''.join(frame.to_bytes(width, 'big') for frame in frames)
    return aligned(b'BRANCHPT', pack('>IB', len(frames) if count is None else count, width) + table)


def info(index, text):
    return aligned(b'AUPRINFO', bytes([index]) + text + b'\0')


def rows(text):
    return [json.loads(line) for line in text.splitlines()]


class DtsHdMarkers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='ooa-hd-markers-')
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        # Three 192-byte Core frames, repeated as in dts_hd_file.py.
        cls.core = (cls.root / 'core-varying.dts').read_bytes() * 2
        cls.units = len(cls.core) // 192
        assert cls.units >= 6 and len(cls.core) == cls.units * 192
        cls.src = cls.root / 'markers.dtshd'

    def write(self, headers, *, metadata=b'', after=b'', before=None, count=None):
        data, _ = programmes(self.core, headers, before=before, count=count, metadata=metadata)
        self.src.write_bytes(data + after)

    def markers(self, *options):
        p = subprocess.run([args.cli, 'markers', self.src, *options], text=True, capture_output=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        table, *found = rows(p.stdout)
        self.assertEqual(table['type'], 'marker_table')
        return table, found

    def fails(self, expected, *options, code=1):
        p = subprocess.run([args.cli, 'markers', self.src, *options], text=True, capture_output=True)
        self.assertEqual(p.returncode, code, p.stdout)
        self.assertIn(expected, p.stderr)

    def two_programmes(self, table):
        # P0 ends exactly at the start of frame 3. P1 trims 221 samples at
        # 96 kHz. The table is out of order, repeats frame 3 and includes
        # the first and last frames. AUPR-HDR follows BRANCHPT.
        n = self.units
        headers = [aupr(0, n, 48000, 512, 537, 3 * 512 - 537), aupr(1, n, 96000, 1024, 221, 5000)]
        self.write(headers, metadata=branch_points(table) + info(1, b'Commentary'),
                   after=info(0, b'Main'), before=1)

    def test_clocks_and_placement(self):
        last = self.units - 1
        self.two_programmes([3, 0, 1, 3, last])
        table, found = self.markers()
        self.assertEqual(table, {'type': 'marker_table', 'kind': 'branch_point', 'present': True,
                                 'entries': 5, 'frames': 4})
        got = [(m['presentation'], m['entry'], m['frame'], m['sample'], m['placement'], m['name']) for m in found]
        self.assertEqual(got, [
            (0, 1, 0, -537, 'leading_trim', 'Main'),
            (0, 2, 1, -25, 'leading_trim', 'Main'),
            (0, 0, 3, 999, 'end', 'Main'),
            (0, 3, 3, 999, 'end', 'Main'),
            (0, 4, last, last * 512 - 537, 'trailing_trim', 'Main'),
            (1, 1, 0, -221, 'leading_trim', 'Commentary'),
            (1, 2, 1, 803, 'audio', 'Commentary'),
            (1, 0, 3, 2851, 'audio', 'Commentary'),
            (1, 3, 3, 2851, 'audio', 'Commentary'),
            (1, 4, last, last * 1024 - 221, 'audio' if last * 1024 - 221 < 5000 else 'trailing_trim',
             'Commentary'),
        ])
        self.assertEqual({m['sample_rate'] for m in found if m['presentation'] == 1}, {96000})

    def test_queries(self):
        self.two_programmes([3, 0, 1, 3, 5])
        _, by_id = self.markers('--presentation', '1')
        _, by_name = self.markers('--presentation-name', 'Commentary')
        self.assertEqual(by_id, by_name)
        self.assertEqual([m['frame'] for m in by_id], [0, 1, 3, 3, 5])
        # Half-open sample ranges on the selected presentation's clock.
        _, window = self.markers('--presentation', '1', '--from-sample', '803', '--to-sample', '2852')
        self.assertEqual([(m['frame'], m['entry']) for m in window], [(1, 2), (3, 0), (3, 3)])
        _, window = self.markers('--presentation', '1', '--from-sample', '804', '--to-sample', '2851')
        self.assertEqual(window, [])
        _, start = self.markers('--presentation-name', 'Main', '--from-sample', '0')
        self.assertEqual([m['placement'] for m in start], ['end', 'end', 'trailing_trim'])
        self.fails('no DTS-HD presentation named Missing', '--presentation-name', 'Missing', code=2)
        self.fails('outside the DTS-HD file directory', '--presentation', '2', code=2)
        self.fails('--from-sample must be less than --to-sample', '--from-sample', '5', '--to-sample', '5', code=2)

    def test_names_in_programmes(self):
        n = self.units
        self.write([aupr(0, n, 48000, 512, 0, n * 512)], metadata=info(0, b'Main mix'))
        programme, = rows(subprocess.check_output([args.cli, 'programmes', self.src], text=True))
        self.assertEqual(programme['name'], 'Main mix')
        self.assertTrue(programme['codec_supported'])
        self.write([aupr(0, n, 48000, 512, 0, n * 512)])
        programme, = rows(subprocess.check_output([args.cli, 'programmes', self.src], text=True))
        self.assertIsNone(programme['name'])

    def test_absent_and_empty_tables(self):
        n = self.units
        header = aupr(0, n, 48000, 512, 0, n * 512)
        self.write([header])
        self.assertEqual(self.markers(), ({'type': 'marker_table', 'kind': 'branch_point', 'present': False,
                                           'entries': 0, 'frames': 0}, []))
        self.write([header], after=branch_points([]))
        table, found = self.markers()
        self.assertTrue(table['present'])
        self.assertEqual((table['entries'], found), (0, []))
        # An unnamed presentation reports null and has no name to match.
        self.write([header], after=branch_points([2]))
        _, (marker,) = self.markers()
        self.assertIsNone(marker['name'])
        self.fails('no DTS-HD presentation named ', '--presentation-name', '', code=2)

    def test_corrupt_tables(self):
        n = self.units
        header = aupr(0, n, 48000, 512, 0, n * 512)
        # DTSHDHDR occupies 16 + 16 bytes, so metadata chunks start at 32.
        self.write([header], metadata=aligned(b'BRANCHPT', pack('>IB', 1, 0) + bytes(3)))
        self.fails('byte 52: unsupported BRANCHPT entry size')
        self.write([header], metadata=branch_points([1], width=9))
        self.fails('byte 52: unsupported BRANCHPT entry size')
        self.write([header], metadata=branch_points([1, 2], count=3))
        self.fails('byte 48: BRANCHPT table exceeds chunk size')
        self.write([header], metadata=branch_points([1, n, 2], width=2))
        self.fails(f'byte {53 + 2}: BRANCHPT frame index past last frame')
        self.write([header], metadata=branch_points([1]) + branch_points([2]))
        self.fails('byte 56: duplicate BRANCHPT')
        self.write([header], metadata=aligned(b'BRANCHPT', b'\0\0\0'))
        self.fails('byte 40: short BRANCHPT')

    def test_corrupt_names(self):
        n = self.units
        header = aupr(0, n, 48000, 512, 0, n * 512)
        self.write([header], metadata=info(1, b'Late'))
        self.fails('byte 48: AUPRINFO presentation index out of range')
        self.write([header], metadata=info(0, b'A') + info(0, b'B'))
        self.fails('byte 68: duplicate AUPRINFO presentation index')
        self.write([header], metadata=info(0, 'Caf\u00e9'.encode()))
        self.fails('byte 52: non-ASCII AUPRINFO text')

    def test_coded_stream_unchanged(self):
        # The table and names must not reach the elementary stream.
        n = self.units
        header = aupr(0, n, 48000, 512, 0, n * 512)
        outputs = []
        for metadata, after in ((b'', b''), (branch_points([0, 2, 2]), info(0, b'Main'))):
            self.write([header], metadata=metadata, after=after)
            dst = self.root / 'coded.bin'
            subprocess.run([args.streams, 'pack', 'dts', self.src, dst], check=True, stdout=subprocess.DEVNULL)
            outputs.append(dst.read_bytes())
            dst.unlink()
        self.assertTrue(any(outputs[0]) and outputs[0] == outputs[1], 'metadata chunks changed the carrier')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path, required=True)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
