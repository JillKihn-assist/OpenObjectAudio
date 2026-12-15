# SPDX-License-Identifier: Apache-2.0
"""End-to-end carrier clock and offline WASAPI format tests. No device calls."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from uuid import UUID

from dts_express_container import express
from truehd_eight import surround
from truehd_probe import stereo
from truehd_render_clock import stream


HERE = Path(__file__).parent


class Delivery(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name)
        subprocess.run([fixture, cls.root], check=True)

    def run_tool(self, *args, reject=False):
        result = subprocess.run(args, capture_output=True, timeout=20)
        if reject:
            self.assertIn(result.returncode, (1, 2), result.stderr)
            self.assertFalse(result.stdout)
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def carrier(self, name, data):
        source = self.root / 'raw.bin'
        source.write_bytes(data)
        direct = self.root / 'direct.iec'
        chunked = self.root / 'chunked.iec'
        direct.unlink(missing_ok=True)
        info = self.run_tool(streams, 'pack', name, source, direct)
        reference = direct.read_bytes()
        for frames in (1, 257, 8191):
            result = self.run_tool(streams, 'pack', name, source, chunked, '--chunk-frames', str(frames))
            self.assertEqual(chunked.read_bytes(), reference)
            chunked.unlink()
            self.assertEqual(result.pop('chunk_frames'), frames)
            count = result.pop('carrier_frames')
            self.assertEqual(count * info['carrier_channels'] * 2, len(reference))
            self.assertGreaterEqual(result.pop('output_reads') * frames, count)
            self.assertEqual(result, info)
        report = self.run_tool(hdmi, '--inspect', direct)
        self.assertEqual(report['passthrough'], 'untested')
        self.assertNotIn('devices', report)
        self.assertNotIn('endpoints', report)
        actual = report['input']
        self.assertEqual(actual['periods'], info['bursts'])
        self.assertEqual(actual['carrier_frames'], count)
        for key in ('format', 'bytes', 'access_units', 'carrier_rate_hz', 'carrier_channels'):
            self.assertEqual(actual[key], info[key])
        return direct, actual

    def descriptor(self, path, subtype, rate, lanes, content_rate, mask, channels, avg=0):
        report = self.run_tool(hdmi, '--wasapi-format', path, str(content_rate), hex(mask), str(avg))
        self.assertEqual(report['passthrough'], 'untested')
        self.assertNotIn('endpoints', report)
        raw = bytes.fromhex(report['requested']['wave_format_hex'])
        guid = UUID(subtype + '-0010-8000-00aa00389b71')
        # The encoded programme and the carrier intentionally differ.
        expected = (0xfffe, lanes, rate, rate * lanes * 2, lanes * 2, 16, 34, 16, mask,
                    guid.bytes_le, content_rate, channels, avg)
        self.assertEqual(struct.unpack('<HHIIHHHHI16sIII', raw), expected)

    def test_ac3_and_eac3(self):
        path, a = self.carrier('ac3', (HERE / 'c_api_mono.ac3').read_bytes() * 5)
        self.assertEqual(a['source_channels'], 1)
        self.descriptor(path, '00000092-0000', 48000, 2, 48000, 4, 1, 4000)
        path, a = self.carrier('eac3', (HERE / 'c_api_room.ec3').read_bytes() * 5)
        self.assertEqual((a['source_rate_hz'], a['source_channels']), (48000, 5))
        self.descriptor(path, '0000000a-0cea', 192000, 2, 48000, 0x37, 5)
        # One six-block 3/2 + LFE syncframe with an opaque payload.
        packet = bytearray.fromhex('0b77001f3f80') + bytes(58)
        path, a = self.carrier('eac3', packet)
        self.descriptor(path, '0000000a-0cea', 192000, 2, 48000, 0x3f, 6)
        for rate, mask in ((44100, 0x3f), (48000, 3), (48000, 0), (48000, 0x8000003f)):
            self.run_tool(hdmi, '--wasapi-format', path, str(rate), hex(mask), reject=True)
        packet[4] |= 0x80
        path, a = self.carrier('eac3', packet)
        self.assertEqual(a['carrier_rate_hz'], 128000)
        self.run_tool(hdmi, '--wasapi-format', path, '32000', '0x3f', reject=True)

    def test_variable_dts_periods(self):
        core = bytearray.fromhex('7ffe8001fc3c3ff0b5e00138') + bytes(1012)
        data = bytearray()
        for n in [512, 2048, 1024, 512, 1024]:
            core[5] = (n // 32 - 1) << 2
            data.extend(core)
        path, a = self.carrier('dts', data)
        self.assertEqual((a['carrier_frames'], a['min_carrier_frames'], a['max_carrier_frames']),
                         (5120, 512, 2048))
        self.assertEqual((a['source_rate_hz'], a['source_channels']), (48000, 2))
        self.descriptor(path, '00000008-0000', 48000, 2, 48000, 3, 2)
        for rate, mask in ((123, 3), (48000, 4), (48000, 0x3f)):
            self.run_tool(hdmi, '--wasapi-format', path, str(rate), hex(mask), reject=True)
        core[10] |= 4  # LFF=2 still describes a single LFE.
        path, a = self.carrier('dts', core)
        self.assertEqual(a['source_channels'], 3)
        core[10] |= 0x10  # XCH changes the layout at the same rate.
        path, a = self.carrier('dts', data + core)
        self.assertIsNone(a['source_channels'])
        self.assertEqual(a['source_rate_hz'], 48000)
        core[10] |= 0x40  # X96 can be decoded at the extended clock.
        path, a = self.carrier('dts', core)
        self.assertIsNone(a['source_rate_hz'])
        self.descriptor(path, '00000008-0000', 48000, 2, 96000, 0xb, 3)
        self.run_tool(hdmi, '--wasapi-format', path, '44100', '0xb', reject=True)
        path, a = self.carrier('dts-hd', (self.root / 'd4-mixed.dts').read_bytes() * 3)
        self.assertEqual(a['carrier_frames'], 6 * 2048)
        self.descriptor(path, '0000000b-0cea', 192000, 8, 48000, 0x63f, 8)
        self.run_tool(hdmi, '--wasapi-format', path, '123', '0x63f', reject=True)

    def test_mat_clock(self):
        path, a = self.carrier('truehd', stream(123 * 40))
        self.assertEqual((a['access_units'], a['periods'], a['carrier_frames']), (123, 6, 6 * 3840))
        path, a = self.carrier('truehd', surround(rate=1))
        self.descriptor(path, '0000000c-0cea', 192000, 8, 96000, 0x63f, 8)
        for code, rate in ((0, 48000), (1, 96000), (2, 192000), (8, 44100), (9, 88200), (10, 176400)):
            path, a = self.carrier('truehd', stereo(rate=code))
            self.assertEqual(a['source_rate_hz'], rate)
            self.descriptor(path, '0000000c-0cea', 176400 if code >= 8 else 192000, 8, rate, 3, 2)
            self.run_tool(hdmi, '--wasapi-format', path, str(rate + 1), '3', reject=True)

    def test_type_iv_clocks(self):
        for rate in (32000, 44100, 48000):
            for multiple in (2, 4):
                data = (self.root / f'ma-{rate * multiple}.dts').read_bytes()
                with self.subTest(rate=rate, multiple=multiple):
                    path, a = self.carrier('dts-hd', data)
                    self.assertEqual((a['carrier_rate_hz'], a['carrier_channels'], a['carrier_frames']),
                                     (4 * rate, 8, 3 * 2048))
                    self.check_type_iv(path, data, 4, 3)
                    if rate == 32000:
                        self.run_tool(hdmi, '--wasapi-format', path, str(rate * multiple), '3', reject=True)
                    else:
                        self.descriptor(path, '0000000b-0cea', 4 * rate, 8, rate * multiple, 3, 2)
                        other = 48000 if rate == 44100 else 44100
                        self.run_tool(hdmi, '--wasapi-format', path, str(other), '3', reject=True)
                    if multiple == 2:
                        path, a = self.carrier('dts-hd-2ch', data)
                        self.assertEqual((a['carrier_rate_hz'], a['carrier_channels'], a['carrier_frames']),
                                         (4 * rate, 2, 3 * 2048))
                        self.check_type_iv(path, data, 2, 3)
                    else:
                        # A smaller carrier cannot silently replace XLL with Core.
                        self.reject_pack('dts-hd-2ch', data)

    def check_type_iv(self, path, data, code, count):
        wire = path.read_bytes()
        period = 2048 << code
        self.assertEqual(len(wire), count * period)
        restored = bytearray()
        for at in range(0, len(wire), period):
            pa, pb, pc, pd = struct.unpack_from('<4H', wire, at)
            self.assertEqual((pa, pb, pc), (0xf872, 0x4e1f, 0x11 | code << 8))
            size, = struct.unpack_from('<H', wire, at + 18)
            self.assertEqual(pd, ((size + 35) // 16) * 16 - 8)
            payload = bytearray(wire[at + 20:at + period])
            payload[::2], payload[1::2] = payload[1::2], payload[::2]
            self.assertFalse(any(payload[size:]))
            restored.extend(payload[:size])
        self.assertTrue(restored == data)

    def reject_pack(self, mode, data):
        source, dst = self.root / 'bad.dts', self.root / 'bad.iec'
        source.write_bytes(data)
        self.run_tool(streams, 'pack', mode, source, dst, reject=True)
        self.assertFalse(dst.exists())

    def test_independent_exss(self):
        for name in ('xll-stereo', 'xll-delay', 'xll-switch'):
            data = (self.root / (name + '.dts')).read_bytes()
            path, a = self.carrier('dts-hd', data)
            self.assertEqual((a['carrier_rate_hz'], a['carrier_channels']), (192000, 8))
            self.check_type_iv(path, data, 4, a['periods'])
        self.reject_pack('dts-hd', (self.root / 'xll-residual.dts').read_bytes())
        for rate in (32000, 44100, 48000):
            samples = express(rate).samples
            data = b''.join(samples)
            self.reject_pack('dts-hd', data)
            self.reject_pack('dts-hd-2ch', samples[1])
            path, a = self.carrier('dts-hd-2ch', data)
            self.assertEqual((a['carrier_rate_hz'], a['carrier_channels'], a['carrier_frames']),
                             (4 * rate, 2, len(samples) * 16384))
            self.check_type_iv(path, data, 5, len(samples))
            self.run_tool(hdmi, '--wasapi-format', path, str(rate), '3', reject=True)

    def test_type_iv_sequence(self):
        # Pc = 0x411 can mean 512 ticks over eight lanes or 2048
        # ticks over two. A single output stream keeps one lane count.
        def track(ticks):
            return (self.root / f'ma-ticks-{ticks}.dts').read_bytes()
        path, _ = self.carrier('dts-hd', track(512))
        first = path.read_bytes()
        path, a = self.carrier('dts-hd-2ch', b''.join(track(n) for n in (2048, 1024, 512, 4096)))
        self.assertEqual((a['min_carrier_frames'], a['max_carrier_frames'], a['carrier_frames']),
                         (2048, 16384, 3 * 4 * (2048 + 1024 + 512 + 4096)))
        other = path.read_bytes()
        self.assertEqual(first[:6], other[:6])
        for wire in (first + other, other + first):
            path.write_bytes(wire)
            self.run_tool(hdmi, '--inspect', path, reject=True)
        # A valid next declaration cannot change the active carrier clock.
        changed = (self.root / 'ma-88200.dts').read_bytes()
        self.reject_pack('dts-hd', track(512) + changed)
        path, _ = self.carrier('dts-hd', changed)
        path.write_bytes(first + path.read_bytes())
        self.run_tool(hdmi, '--inspect', path, reject=True)

    def test_invalid_delivery_and_damaged_wire(self):
        src, dst = self.root / 'source.ac3', self.root / 'output.iec'
        src.write_bytes((HERE / 'c_api_mono.ac3').read_bytes() * 4)
        for value in ('0', '-1', '65536', 'abc'):
            self.run_tool(streams, 'pack', 'ac3', src, dst, '--chunk-frames', value, reject=True)
            self.assertFalse(dst.exists())
        self.run_tool(streams, 'pack', 'ac3', src, dst, '--chunk-frames', '32')
        wire = dst.read_bytes()
        for data in (wire[:-1], wire[:6] + b'\xf8\xff' + wire[8:], wire[:2048] + b'\x01' + wire[2049:]):
            dst.write_bytes(data)
            self.run_tool(hdmi, '--inspect', dst, reject=True)
            self.run_tool(hdmi, '--wasapi-format', dst, '48000', '4', reject=True)


if __name__ == '__main__':
    streams, hdmi, fixture = sys.argv[1:4]
    del sys.argv[1:4]
    unittest.main()
