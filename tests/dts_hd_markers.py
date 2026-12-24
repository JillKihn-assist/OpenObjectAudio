# SPDX-License-Identifier: Apache-2.0
"""DTS-HD BRANCHPT branch points and AUPRINFO names, ATSC A/103 Annex E Tables E.13 and E.20."""
import argparse
from pathlib import Path
from struct import pack
import subprocess
import tempfile
import unittest

from dts_hd_mp4_cli import hd
from dts_mp4_cli import rows
from fixtures.dts_hd_file import aupr, chunk, programmes
from fixtures.dts_mix import mix_au, xll_parts


def aligned(tag, payload):
    # Every chunk size is a whole number of DWORDs (E.2.1).
    return chunk(tag, payload + bytes(-len(payload) % 4))


def branch_points(frames, width=3, count=None):
    table = b''.join(frame.to_bytes(width, 'big') for frame in frames)
    return aligned(b'BRANCHPT', pack('>IB', len(frames) if count is None else count, width) + table)


def info(index, text):
    return aligned(b'AUPRINFO', bytes([index]) + text + b'\0')


class DtsHdMarkers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='ooa-hd-markers-')
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cores = hd(cls.root / 'core-varying.dts').samples * 2
        ma = xll_parts(hd(cls.root / 'ma-96000.dts').samples, buffered=False) * 2
        cls.core = b''.join(cores)
        cls.dual = b''.join(mix_au(pair, (None, None), masks=(1, 2), links=(0, 1), rates=(48000, 96000))
                            for pair in zip(cores, ma))
        cls.units = len(cores)
        cls.src = cls.root / 'markers.dtshd'

    def write(self, headers, *, metadata=b'', after=b'', before=None, audio=None):
        data, _ = programmes(self.core if audio is None else audio, headers, before=before, metadata=metadata)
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
        self.assertFalse(p.stdout)
        self.assertIn(expected, p.stderr)

    def two_programmes(self, table, second=b'Commentary'):
        # P0 ends exactly at the start of frame 3. P1 trims 221 samples at
        # 96 kHz. The table is out of order, repeats frame 3 and includes
        # the first and last frames. AUPR-HDR follows BRANCHPT.
        n = self.units
        headers = [aupr(0, n, 48000, 512, 537, 3 * 512 - 537), aupr(1, n, 96000, 1024, 221, 5000)]
        self.write(headers, metadata=branch_points(table) + info(1, second),
                   after=info(0, b'Main'), before=1, audio=self.dual)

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
        directory = rows(subprocess.check_output([args.cli, 'programmes', self.src], text=True))
        self.assertEqual([(p['presentation'], p['name'], p['container_sample_rate'], p['encoder_delay'])
                          for p in directory], [(0, 'Main', 48000, 537), (1, 'Commentary', 96000, 221)])
        for m in found:
            p = directory[m['presentation']]
            self.assertEqual(m['sample_rate'], p['container_sample_rate'])

    def test_directory_disagrees_with_audio(self):
        n = self.units
        # A Core-only AU has one presentation at 48 kHz.
        low = aupr(0, n, 48000, 512, 0, n * 512)
        high = aupr(1, n, 96000, 1024, 0, n * 1024)
        self.write([low, high], metadata=branch_points([1]))
        self.fails('DTS-HD presentation count disagrees with DTSHDHDR at byte 152')
        self.write([aupr(0, n, 96000, 1024, 0, n * 1024)], metadata=branch_points([1]))
        self.fails('DTS-HD sample rate disagrees with AUPR-HDR at byte 112')

    def test_shared_name_and_negative_window(self):
        self.two_programmes([0, 1, 2], second=b'Main')
        _, leading = self.markers('--presentation-name', 'Main', '--from-sample', '-221', '--to-sample', '0')
        self.assertEqual([(m['presentation'], m['sample']) for m in leading], [(0, -25), (1, -221)])
        self.fails('mutually exclusive', '--presentation-name', 'Main', '--presentation', '0', code=2)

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

    def test_chunk_boundaries(self):
        n = self.units
        header = aupr(0, n, 48000, 512, 0, n * 512)
        # An aligned name may occupy the entire chunk. A NUL terminates the
        # name before a reserved extension whose bytes need not be ASCII.
        for payload in (b'\0ABC', b'\0ABC\0' + b'\xff' * 65539):
            self.write([header], metadata=chunk(b'AUPRINFO', payload), after=branch_points([2], width=8))
            _, (marker,) = self.markers('--presentation-name', 'ABC')
            self.assertEqual((marker['frame'], marker['sample']), (2, 1024))
        self.write([header], metadata=branch_points([1 << 32], width=8))
        self.fails('byte 53: BRANCHPT frame index past last frame')

    def test_index_limits(self):
        n = self.units
        header = aupr(0, n, 48000, 512, 0, n * 512)
        self.write([header], metadata=info(0, b'A' * 65537))
        self.fails('byte 65585: AUPRINFO text exceeds 64 KiB')

        # Complete, sparse table. The query must enforce its index budget
        # before allocating the index or emitting any rows.
        self.write([header])
        count = (1 << 24) + 1
        with self.src.open('r+b') as f:
            pos = f.seek(0, 2)
            size = (5 + count + 3) & ~3
            f.write(pack('>8sQIB', b'BRANCHPT', size, count, 1))
            f.truncate(pos + 16 + size)
        self.fails(f'byte {pos + 16}: too many BRANCHPT entries to index', '--to-sample', '0')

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
        # Packing validates branch indices even though it does not retain them.
        self.write([header], metadata=branch_points([n]))
        p = subprocess.run([args.streams, 'pack', 'dts', self.src, dst], text=True, capture_output=True)
        self.assertEqual(p.returncode, 1, p.stdout)
        self.assertIn('byte 53: BRANCHPT frame index past last frame', p.stderr)
        self.assertFalse(dst.exists())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path, required=True)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
