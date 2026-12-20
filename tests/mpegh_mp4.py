# SPDX-License-Identifier: Apache-2.0
"""Single-stream MHAS samples in ordinary and fragmented MP4."""
import sys
import unittest

from coded_mp4_fixture import MovieTest, box, full, movie, words


def packet(kind, payload, label=1):
    # Small MHAS payloads, including extended packet types and labels.
    fields = f'{min(kind, 7):03b}' + (f'{kind-7:08b}' if kind >= 7 else '')
    fields += f'{min(label, 3):02b}' + (f'{label-3:08b}' if label >= 3 else '')
    fields += f'{len(payload):011b}'
    return int(fields, 2).to_bytes(len(fields) // 8, 'big') + payload


# Self-authored 48 kHz stereo configuration and scene, with group 4 and preset 2.
STEREO = bytes.fromhex('0b190080020200')
CFG = packet(1, STEREO)
SCENE = packet(3, bytes.fromhex('c1c084d80c06000111c0248008'))
SYNC = packet(6, b'\xa5', 0)
BUFFER = packet(14, b'\0')
TRIM = packet(17, b'\xa0\x60')
IFRAME = packet(2, b'\x80')  # Independence flag only, no audio decoding.
NEXT = packet(2, b'\0')
FIRST = SYNC + CFG + SCENE + BUFFER + TRIM + IFRAME
MHAC = box(b'mhaC', bytes([1, 11, 2, 0, len(STEREO)]) + STEREO)


def wrap(*samples, codec=b'mhm1', boxes=b'', ticks=None, **options):
    return movie(samples, ticks or [1024] * len(samples), codec, boxes, scale=48000, **options)


class MhmMovies(MovieTest):
    format_name = 'mpegh'

    def test_coded_order(self):
        for fmt in ('mhas', 'mpegh'):
            reference = self.inspect(FIRST + NEXT, fmt=fmt, stream=None)
            for start, boxes in [(None, b''), ((1 << 35) + 17, MHAC)]:
                data, pos = wrap(FIRST, NEXT, ticks=[928, 1024], boxes=boxes, sync=[True, False], start=start)
                rows = self.inspect(data, fmt=fmt)
                self.assertEqual(len(rows), len(reference))
                for row, raw in zip(rows, reference):
                    self.assertEqual({key: row[key] for key in raw}, raw)
                    self.assertEqual(row['packet_file_offset'], pos + raw['offset'])
                    first = raw['offset'] < len(FIRST)
                    self.assertEqual(row['mp4_offset'], pos if first else pos + len(FIRST))
                    self.assertEqual(row['mp4_bytes'], len(FIRST if first else NEXT))
                    self.assertEqual(row['mp4_sync'], first)
                    self.assertEqual(row['decode_time'], (start or 0) + (0 if first else 928))
                    self.assertEqual((row['duration'], row['timescale']), (928 if first else 1024, 48000))
                    self.assertEqual(row.get('mhac_profile_level'), 11 if boxes else None)
                    self.assertEqual(row.get('mhac_reference_layout'), 2 if boxes else None)
                if fmt == 'mpegh':
                    self.assertEqual(rows[-2]['truncation']['samples'], 96)
                    self.assertNotIn('truncation', rows[-1])
                    self.assertEqual(rows[-1]['scene_offset'], len(SYNC + CFG))

    def test_preroll_source_bits(self):
        config = bytes.fromhex('0b1900800216602000')
        au = bytes.fromhex('c1d216320100042cc04001200050002b')
        for start in (None, 1000):
            data, _ = wrap(packet(1, config) + packet(2, au), start=start)
            _, frame = self.inspect(data)
            base = (frame['packet_file_offset'] + frame['header_bytes']) * 8
            raw = ''.join(f'{v:08b}' for v in data)

            def extract(offset, size):
                return int(raw[base + offset:base + offset + 8 * size], 2).to_bytes(size, 'big')

            roll = frame['preroll']
            self.assertEqual(extract(roll['config_bit_offset'], roll['config_bytes']), config)
            inner, = roll['frames']
            self.assertEqual(extract(inner['bit_offset'], inner['bytes']), b'\x80\x01')
            self.inspect(wrap(packet(1, config) + packet(2, au[:-1]), start=start)[0], reject=True)

    def test_fragment_reconfiguration(self):
        data, _ = wrap(FIRST, ticks=[928], start=20)
        next_sample = packet(1, STEREO, 2) + packet(2, b'\x80', 2)
        header = full(b'tfhd', words(7, 1024, len(next_sample)), 0x20018)

        def moof(offset):
            run = full(b'trun', words(1, offset), 1)
            return box(b'moof', full(b'mfhd', words(2)) + box(b'traf', header + run))

        prefix = data + moof(len(moof(0)) + 8)
        rows = self.inspect(prefix + box(b'mdat', next_sample))
        cfg, frame = rows[-2:]
        self.assertEqual(cfg['packet_file_offset'], len(prefix) + 8)
        self.assertEqual(frame['packet_file_offset'], len(prefix) + 8 + len(packet(1, STEREO, 2)))
        self.assertEqual((frame['decode_time'], frame['config_offset'], frame['label']), (948, len(FIRST), 2))
        self.assertNotIn('scene_offset', frame)

    def test_sample_boundaries(self):
        # The concatenation is valid MHAS. A partial packet must not borrow
        # the rest of its payload from the next MP4 sample.
        good = CFG + IFRAME
        self.assertEqual(len(self.inspect(good + NEXT, stream=None)), 3)
        for start in (None, 1000):
            data, pos = wrap(good[:-1], good[-1:] + NEXT, start=start, sync=[True, False])
            error = self.inspect(data, reject=True)
            self.assertIn(f'byte {pos + len(CFG)}:', error)
        for sample in [CFG, good + NEXT, good + TRIM, CFG + packet(9, b'\0\0') + IFRAME,
                       CFG + BUFFER + SCENE + IFRAME, CFG + packet(2, b'\x80', 2)]:
            self.inspect(wrap(sample)[0], reject=True)

    def test_sync_semantics(self):
        # An independent frame need not be a sync sample. In-band
        # configuration and the container's sync flag have distinct roles.
        good = CFG + IFRAME
        rows = self.inspect(wrap(good, IFRAME, sync=[True, False])[0])
        self.assertTrue(rows[-1]['independent'])
        self.assertFalse(rows[-1]['mp4_sync'])
        for start in (None, 0):
            for frames, sync in [([IFRAME], [True]), ([CFG + NEXT], [True]),
                                 ([good], [False]), ([good, good], [True, False])]:
                self.inspect(wrap(*frames, sync=sync, boxes=MHAC, start=start)[0], reject=True)

    def test_entry_and_stream_scope(self):
        good = CFG + IFRAME
        self.inspect(wrap(good)[0], stream=0, reject=True)
        for codec in (b'mha1', b'mha2', b'mhm2'):
            self.inspect(wrap(good, codec=codec, boxes=MHAC)[0], reject=True)
        for boxes in [MHAC + MHAC, box(b'mhaC', b'\x02\x0b\x02\0\0'),
                      box(b'mhaC', b'\x01\x0b\x02\0\x01'), box(b'maeM', b'')]:
            self.inspect(wrap(good, boxes=boxes)[0], reject=True)
        aux = packet(1, STEREO, 17) + packet(2, b'\x80', 17)
        self.inspect(wrap(aux)[0], reject=True)


if __name__ == '__main__':
    MhmMovies.tool = sys.argv.pop(1)
    unittest.main()
