# SPDX-License-Identifier: Apache-2.0
"""Single-stream MPEG-H samples in ordinary and fragmented MP4."""
import sys
import unittest

from coded_mp4_fixture import MovieTest, box, full, movie, words


def packet(kind, payload, label=1):
    # Small MHAS payloads, including extended packet types and labels.
    fields = f'{min(kind, 7):03b}'
    if kind >= 7:
        fields += f'{min(kind - 7, 255):08b}'
    if kind >= 262:
        fields += f'{kind - 262:08b}'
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
ROLL_CONFIG = bytes.fromhex('0b1900800216602000')
ROLL_AU = bytes.fromhex('c1d216320100042cc04001200050002b')
ROLL_MHAC = box(b'mhaC', bytes([1, 11, 2, 0, len(ROLL_CONFIG)]) + ROLL_CONFIG)


def wrap(*samples, codec=b'mhm1', boxes=b'', ticks=None, **options):
    return movie(samples, ticks or [1024] * len(samples), codec, boxes, scale=48000, **options)


def append_fragment(data, sample, *, sync=True):
    header = full(b'tfhd', words(7, 1024, len(sample), 0 if sync else 0x10000), 0x20038)

    def moof(offset):
        run = full(b'trun', words(1, offset), 1)
        return box(b'moof', full(b'mfhd', words(2)) + box(b'traf', header + run))

    prefix = data + moof(len(moof(0)) + 8)
    return prefix + box(b'mdat', sample), len(prefix) + 8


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

    def check_preroll(self, data, position, roll):
        raw = ''.join(f'{v:08b}' for v in data)

        def extract(offset, size):
            start = 8 * position + offset
            return int(raw[start:start + 8 * size], 2).to_bytes(size, 'big')

        self.assertEqual(extract(roll['config_bit_offset'], roll['config_bytes']), ROLL_CONFIG)
        inner, = roll['frames']
        self.assertEqual(extract(inner['bit_offset'], inner['bytes']), b'\x80\x01')

    def test_preroll_source_bits(self):
        cfg = packet(1, ROLL_CONFIG)
        for start in (None, 1000):
            data, _ = wrap(cfg + packet(2, ROLL_AU), start=start)
            _, frame = self.inspect(data)
            self.check_preroll(data, frame['packet_file_offset'] + frame['header_bytes'], frame['preroll'])
            self.inspect(wrap(cfg + packet(2, ROLL_AU[:-1]), start=start)[0], reject=True)

    def test_mha1_out_of_band(self):
        config, pre, _ = self.inspect(packet(1, ROLL_CONFIG) + packet(2, ROLL_AU) + IFRAME, stream=None)
        for start in (None, (1 << 34) + 128):
            data, pos = wrap(ROLL_AU, b'\x80', codec=b'mha1', boxes=ROLL_MHAC, sync=[True, False], start=start)
            first, second = self.inspect(data)
            for i, row in enumerate((first, second)):
                self.assertEqual(row['sample_entry'], 'mha1')
                self.assertEqual((row['mhac_profile_level'], row['mhac_reference_layout']), (11, 2))
                self.assertEqual(row['config_file_offset'], data.index(ROLL_MHAC) + 13)
                self.assertEqual((row['offset'], row['mp4_offset']), (i * len(ROLL_AU), pos + i * len(ROLL_AU)))
                self.assertEqual(row['bytes'], 1 if i else len(ROLL_AU))
                self.assertEqual(row['mp4_bytes'], row['bytes'])
                self.assertEqual(row['decode_time'], (start or 0) + i * 1024)
                self.assertEqual((row['duration'], row['timescale']), (1024, 48000))
                self.assertTrue(row['independent'])
                self.assertEqual((row['timing']['samples'], row['clock_delta_ticks']), (1024, 0))
                self.assertEqual(row['mp4_sync'], i == 0)
                self.assertFalse(set(row) & {'type', 'label', 'header_bytes', 'packet_file_offset'})
            self.assertEqual(first['config'], config['config'])
            self.assertEqual(first['preroll'], pre['preroll'])
            self.check_preroll(data, first['mp4_offset'], first['preroll'])
            self.assertNotIn('config', second)
            self.assertNotIn('preroll', second)
            self.inspect(data, fmt='mhas', reject=True)

    def test_splice_keeps_the_two_retained_intervals(self):
        # One 1024-sample interval shared by a tail and the following head.
        left = CFG + packet(17, bytes.fromhex('8130')) + IFRAME
        right = CFG + packet(17, bytes.fromhex('a2d0')) + IFRAME
        for start in (None, 1 << 54):
            rows = self.inspect(wrap(left, right, NEXT, ticks=[720, 304, 1024],
                                     sync=[True, True, False], start=start)[0])
            frames = [r for r in rows if r['type'] == 2]
            self.assertEqual([(f['timing']['first_sample'], f['timing']['samples']) for f in frames],
                             [(0, 720), (720, 304), (0, 1024)])
            self.assertEqual([f['clock_delta_ticks'] for f in frames], [0, 0, 0])
            self.assertEqual(frames[-1]['decode_time'], (start or 0) + 1024)
            drift = self.inspect(wrap(left, right, start=start)[0])
            self.assertEqual(drift[-1]['clock_delta_ticks'], 1024)
        self.inspect(wrap(CFG + packet(17, bytes.fromhex('8401')) + IFRAME)[0], reject=True)
        row = self.inspect(wrap(CFG + packet(17, bytes.fromhex('0401')) + IFRAME)[0])[-1]
        self.assertEqual(row['timing']['samples'], 1024)

    def test_rate_conversion_and_fractional_media_clock(self):
        for index, count in [(3, 1024), (5, 1536), (6, 2048), (8, 3072)]:
            config = packet(1, bytes([11, (index << 3) | 1]) + STEREO[2:])
            row = self.inspect(wrap(config + IFRAME, ticks=[count])[0])[-1]
            self.assertEqual(row['timing'], dict(sample_rate=48000, frame_samples=count, first_sample=0, samples=count))
            self.assertEqual(row['clock_delta_ticks'], 0)
        # LC level 5 at 48 kHz admits two rates. A container timescale
        # alone cannot establish which one the receiver will use.
        ambiguous = packet(1, bytes([15]) + STEREO[1:]) + IFRAME
        row = self.inspect(wrap(ambiguous)[0])[-1]
        self.assertNotIn('timing', row)
        self.assertNotIn('clock_delta_ticks', row)
        cfg = packet(1, bytes([11, 0x21]) + STEREO[2:])
        # At 44.1 kHz the nearest end ticks are 23, 46, 70 and 93.
        for start in (None, (1 << 54) + 127):
            data, _ = movie([cfg + IFRAME, NEXT, NEXT, NEXT], [23, 23, 24, 23], b'mhm1', b'',
                            scale=1000, start=start, sync=[True, False, False, False])
            rows = self.inspect(data)
            self.assertEqual([r['clock_delta_ticks'] for r in rows[1:]], [0] * 4)

    def test_mha1_entry_and_frame_boundaries(self):
        empty = box(b'mhaC', b'\x01\x0b\x02\0\0')
        wrong_profile = box(b'mhaC', bytes([1, 12, 2, 0, len(ROLL_CONFIG)]) + ROLL_CONFIG)
        for boxes in (b'', empty, wrong_profile, ROLL_MHAC * 2, ROLL_MHAC + box(b'maeI', b''),
                      ROLL_MHAC + box(b'maeM', b''), box(b'mhaC', b'\x01\x0b\x02\0\x01\x0b')):
            with self.subTest(boxes=boxes):
                self.inspect(wrap(ROLL_AU, codec=b'mha1', boxes=boxes)[0], reject=True)
        self.inspect(wrap(ROLL_AU, codec=b'mha1', boxes=ROLL_MHAC, channels=2)[0], reject=True)
        for start in (None, 0):
            for frame in (b'', b'\x80', ROLL_AU[:-1], CFG + IFRAME):
                data, _ = wrap(frame, ROLL_AU, codec=b'mha1', boxes=ROLL_MHAC, start=start)
                self.inspect(data, reject=True)
            data, _ = wrap(b'\x80', codec=b'mha1', boxes=ROLL_MHAC, sync=[False], start=start)
            self.inspect(data, reject=True)

    def test_mha1_fragment_access(self):
        first, _ = wrap(ROLL_AU, codec=b'mha1', boxes=ROLL_MHAC, start=2400)
        data, pos = append_fragment(first, ROLL_AU)
        _, second = self.inspect(data)
        self.assertEqual((second['mp4_offset'], second['decode_time']), (pos, 3424))
        self.check_preroll(data, pos, second['preroll'])
        self.inspect(append_fragment(first, b'\x80', sync=False)[0], reject=True)
        self.inspect(append_fragment(first, b'\x80', sync=True)[0], reject=True)

    def test_fragment_reconfiguration(self):
        data, _ = wrap(FIRST, ticks=[928], start=20)
        next_sample = packet(1, STEREO, 2) + packet(2, b'\x80', 2)
        data, pos = append_fragment(data, next_sample)
        rows = self.inspect(data)
        cfg, frame = rows[-2:]
        self.assertEqual(cfg['packet_file_offset'], pos)
        self.assertEqual(frame['packet_file_offset'], pos + len(packet(1, STEREO, 2)))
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
