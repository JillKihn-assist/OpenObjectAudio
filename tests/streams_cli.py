# SPDX-License-Identifier: Apache-2.0
"""Elementary file boundaries, carrier recovery and output ownership."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from truehd_render_clock import stream

HERE = Path(__file__).parent


def swap(data):
    out = bytearray(len(data))
    out[::2], out[1::2] = data[1::2], data[::2]
    return bytes(out)


class StreamFiles(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.src = Path(work.name) / 'in.bin'
        self.dst = Path(work.name) / 'out.iec'

    def invoke(self, codec, data, *, pack=False, reject=False):
        self.src.write_bytes(data)
        args = [TOOL, 'pack' if pack else 'inspect', codec, self.src]
        if pack:
            args.append(self.dst)
        result = subprocess.run(args, capture_output=True, timeout=15)
        if reject:
            self.assertGreater(result.returncode, 0, args)
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        return [json.loads(line) for line in result.stdout.splitlines()]

    def test_probe_boundaries(self):
        ac = bytes.fromhex('ac4000100014f4000020c0400006200000b80100'
                           'ac4100100024f4000020c0400006200000b8010087b4')
        a, b = self.invoke('ac4', ac)
        self.assertEqual((a['sequence'], b['sequence'], b['offset'], b['crc']), (1, 2, 20, True))
        sync = bytes.fromhex('40411bf22a18032060736e') + bytes([0xa5]) * 15
        predicted = bytes.fromhex('71c442e8140b') + bytes([0x5a]) * 11
        a, b = self.invoke('dts-uhd', sync + predicted)
        self.assertEqual((a['bytes'], b['offset'], b['audio_bytes'], b['sync']), (26, 26, 11, False))
        self.invoke('dts-uhd', predicted, reject=True)
        packets = bytes.fromhex('c001a528020b1968018048028000')
        rows = self.invoke('mhas', packets)
        self.assertEqual([(r['offset'], r['type']) for r in rows], [(0, 6), (3, 1), (7, 3), (10, 2)])
        for fmt, data in [('ac4', ac), ('dts-uhd', sync + predicted), ('mhas', packets)]:
            self.invoke(fmt, data[:-1], reject=True)
            self.invoke(fmt, b'', reject=True)

    def test_uhd_object_identity(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        coded = (self.src.parent / 'movement.dtsuhd').read_bytes()
        a, b = self.invoke('dts-uhd-objects', coded)
        self.assertEqual((a['start_sample'], b['start_sample'], b['offset']), (0, 512, a['bytes']))
        self.assertEqual([x['signal_id'] for x in a['objects']], [770, 769])
        self.assertTrue(all(s['peak'] > 0 for s in a['signals']))
        first = {x['element_id']: x for x in a['objects']}
        for obj in b['objects']:
            old = first[obj['element_id']]
            self.assertEqual((old['signal_id'], old['points'][0]['gain']),
                             (obj['signal_id'], obj['points'][0]['gain']))
            self.assertGreater(old['points'][0]['xyz'][1], 0)
            self.assertLess(obj['points'][0]['xyz'][1], 0)
        self.invoke('dts-uhd-objects', coded[b['offset']:], reject=True)
        self.invoke('dts-uhd-objects', coded[:-1], reject=True)

    def test_dts_reader_lookahead(self):
        core = bytes.fromhex('7ffe8001fc3c3ff0b5e00138') + bytes(1012)
        for count in (32, 33):  # 32 KiB exact EOF and a further full AU.
            data = core * count
            rows = self.invoke('dts', data)
            self.assertEqual([r['offset'] for r in rows], list(range(0, len(data), 1024)))
            result, = self.invoke('dts', data, pack=True)
            self.assertEqual(result['bytes'], count * 2048)
            self.assertEqual(swap(self.dst.read_bytes()[8:1032]), core)
            self.dst.unlink()
        self.invoke('dts-hd', core, pack=True, reject=True)
        self.assertFalse(self.dst.exists())

    def test_preserve_payload_and_rollback(self):
        for fmt, fixture, pc, period in [('ac3', 'c_api_mono.ac3', 1, 6144),
                                          ('eac3', 'c_api_room.ec3', 21, 24576)]:
            frame = (HERE / fixture).read_bytes()
            data = frame + swap(frame)
            report, = self.invoke(fmt, data, pack=True)
            self.assertEqual((report['access_units'], report['bursts'], report['bytes']), (2, 2, period * 2))
            content = self.dst.read_bytes()
            self.assertEqual(content[:period], content[period:])
            pa, pb, code, length = struct.unpack_from('<4H', content)
            self.assertEqual((pa, pb, code & 31), (0xf872, 0x4e1f, pc))
            self.assertEqual(length, len(frame) * (8 if pc == 1 else 1))
            self.assertEqual(swap(content[8:8+len(frame)]), frame)
            self.invoke(fmt, frame, pack=True, reject=True)
            self.assertEqual(self.dst.read_bytes(), content)
            self.dst.unlink()
            self.invoke(fmt, data + frame[:-1], pack=True, reject=True)
            self.assertFalse(self.dst.exists())
            self.invoke('ac3' if pc == 21 else 'eac3', frame, pack=True, reject=True)
            self.assertFalse(self.dst.exists())

    def test_truehd_flush(self):
        data = stream(49 * 40)
        report, = self.invoke('truehd', data, pack=True)
        self.assertEqual((report['access_units'], report['bursts'], report['carrier_rate_hz'],
                          report['carrier_channels']), (49, 3, 192000, 8))
        content = self.dst.read_bytes()
        self.assertEqual(len(content), 3 * 61440)
        pos = 0
        for i in range(49):
            n = (int.from_bytes(data[pos:pos+2], 'big') & 4095) * 2
            if i % 24 == 0:
                start = (i // 24) * 61440
                self.assertEqual(struct.unpack_from('<4H', content, start), (0xf872, 0x4e1f, 22, 61424))
                self.assertEqual(swap(content[start+28:start+28+n]), data[pos:pos+n])
            pos += n
        self.assertEqual(pos, len(data))
        self.dst.unlink()
        self.invoke('truehd', data[:-1], pack=True, reject=True)
        self.assertFalse(self.dst.exists())


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    GENERATOR = sys.argv.pop(1)
    unittest.main()
