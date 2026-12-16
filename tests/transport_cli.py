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

from dts_ace import frame, spectral
from dts_ace_mp4 import pair, track as ace_track
from dts_express_container import express
from dts_hd_mp4_cli import hd as core_track
from dts_mp4_fixture import mp4, pcm_track, track
from fixtures.dts_embedded import core_parts, embedded, multiplex, packet, split, split_core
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

    def carrier(self, name, data, *opts, physical_aus=None):
        source = self.root / 'raw.bin'
        source.write_bytes(data)
        direct = self.root / 'direct.iec'
        chunked = self.root / 'chunked.iec'
        direct.unlink(missing_ok=True)
        info = self.run_tool(streams, 'pack', name, source, direct, *opts)
        reference = direct.read_bytes()
        for frames in (1, 257, 8191):
            result = self.run_tool(streams, 'pack', name, source, chunked, *opts, '--chunk-frames', str(frames))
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
        # Extracting compatible Core may consume several ExSS AUs per period.
        self.assertEqual(info['access_units'], actual['access_units'] if physical_aus is None else physical_aus)
        for key in ('format', 'bytes', 'carrier_rate_hz', 'carrier_channels'):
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

    def reject_pack(self, mode, data, *opts):
        source, dst = self.root / 'bad.dts', self.root / 'bad.iec'
        source.write_bytes(data)
        self.run_tool(streams, 'pack', mode, source, dst, *opts, reject=True)
        self.assertFalse(dst.exists())

    def check_multi(self, samples, clock, ticks, rate, lanes, count, factor):
        path, info = self.carrier('dts-uhd', b''.join(samples), '--carrier-channels', str(lanes),
                                  '--bursts-per-au', str(count), '--delay-factor', str(factor))
        self.assertEqual((info['source_rate_hz'], info['carrier_rate_hz'], info['carrier_channels']),
                         (rate, clock * 4, lanes))
        self.assertEqual((info['access_units'], info['periods'], info['bursts_per_au'], info['delay_factor']),
                         (len(samples), len(samples) * count, count, factor))
        wire = path.read_bytes()
        # Table 6 counts two-word frames, independent of the number of lanes.
        period = ticks * 4 * lanes * 2 // count
        code = (2048, 4096, 8192, 16384, 32768, 65536).index(period)
        control = (1, 2, 4, 8).index(count) * 32 + (8, 4, 2, 1).index(factor)
        self.assertEqual(len(wire), period * count * len(samples))
        for n, sample in enumerate(samples):
            restored = bytearray()
            for i in range(count):
                at = (n * count + i) * period
                pa, pb, pc, pd = struct.unpack_from('<4H', wire, at)
                self.assertEqual((pa, pb, pc), (0xf872, 0x4e1f, 0x811 + 256 * code))
                self.assertEqual(pd, 1 + len(sample) // count + (i < len(sample) % count))
                payload = bytearray(wire[at + 8:at + period])
                payload[::2], payload[1::2] = payload[1::2], payload[::2]
                self.assertEqual(payload[0], control + 4 * i)
                self.assertFalse(any(payload[pd:]))
                restored.extend(payload[1:pd])
            self.assertTrue(restored == sample)
        self.run_tool(hdmi, '--wasapi-format', path, str(rate), '3', reject=True)

    def test_multi_burst(self):
        for count, factor in ((1, 2), (2, 1), (4, 8), (8, 4)):
            samples = tuple(frame(spectral(True, i), True, sync=not i, rate=44100) for i in (False, True))
            self.check_multi(samples, 44100, 1024, 44100, 2, count, factor)
        for name, rate, clock in (('pbr', 48000, 48000), ('192000-pbr', 192000, 48000),
                                  ('176400', 176400, 44100), ('192000-long', 192000, 48000)):
            audio = track(self.root / f'objects-{name}.dtsuhd')
            self.check_multi(audio.samples, clock, audio.ticks, rate, 8, 4, 2)
        data = (self.root / 'objects-128000.dtsuhd').read_bytes()
        _, info = self.carrier('dts-uhd', data, '--delay-factor', '1')
        self.assertEqual((info['carrier_rate_hz'], info['carrier_frames']), (128000, 4096))

    def test_multi_mp4(self):
        samples = pair()
        tracks = [pcm_track(), ace_track(samples * 2, 6), track(self.root / 'objects-192000-pbr.dtsuhd')]
        opts = ('--delay-factor', '4')
        for index, t in enumerate(tracks[1:], 1):
            path, _ = self.carrier('dts-uhd', b''.join(t.samples), *opts)
            reference = path.read_bytes()
            for fragmented in (False, True):
                movie, _ = mp4(*tracks, fragmented=fragmented, fragment_size=2)
                path, _ = self.carrier('dts-uhd', movie, *opts, '--coded-stream', str(index))
                self.assertTrue(reference == path.read_bytes())
        # Same concatenated elementary stream, wrong MP4 sample boundary.
        short = ace_track((samples[0][:-1], samples[0][-1:] + samples[1]), 6)
        for movie in (mp4(short)[0], mp4(tracks[1], sync=False)[0], mp4(tracks[0])[0]):
            self.reject_pack('dts-uhd', movie, *opts, '--coded-stream', '0')

    def test_multi_reject(self):
        opts = ('--delay-factor', '2')
        data = b''.join(pair())
        self.reject_pack('dts-uhd', data)
        self.reject_pack('dts-uhd', data, *opts, '--bursts-per-au', '3')
        self.reject_pack('dts-uhd', data[:-1], *opts)
        # Eight bursts on two lanes would require a reserved 256-frame period.
        short = track(self.root / 'objects-pbr.dtsuhd')
        self.reject_pack('dts-uhd', b''.join(short.samples), *opts, '--carrier-channels', '2',
                         '--bursts-per-au', '8')
        self.reject_pack('dts-uhd', short.samples[0], *opts)
        self.reject_pack('dts-uhd', data + b''.join(short.samples), *opts)
        large = (self.root / 'objects-192000-long.dtsuhd').read_bytes()
        self.reject_pack('dts-uhd', large, *opts, '--bursts-per-au', '2')
        path, _ = self.carrier('dts-uhd', data, *opts)
        wire = path.read_bytes()
        period = 16384
        for pos, mask in ((5, 4), (8, 1), (9, 128), (period + 9, 4), (period + 9, 32),
                          (period + 9, 1), (period - 1, 1)):
            bad = bytearray(wire)
            bad[pos] ^= mask
            path.write_bytes(bad)
            self.run_tool(hdmi, '--inspect', path, reject=True)
        for bad in (wire[:-period], wire[:period] + wire[2 * period:], wire[:-1]):
            path.write_bytes(bad)
            self.run_tool(hdmi, '--inspect', path, reject=True)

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

    def test_compatible_core(self):
        opts = ('--presentation', '0')
        for name, kind, channels in [('ma-stereo', 19, 2), ('xxch-5', 20, 8), ('d4-history', 21, 8)]:
            units = core_track(self.root / (name + '.dts')).samples
            cores = b''.join(split(au)[0] for au in units)
            source = b''.join(embedded(units, kind, channels))
            path, _ = self.carrier('dts', cores)
            reference = path.read_bytes()
            for data in (cores, b''.join(units), source):
                path, _ = self.carrier('dts-compatible', data, *opts)
                self.assertTrue(path.read_bytes() == reference)
            # Full Type IV retains the on-wire sync. Core extraction is explicit.
            path, _ = self.carrier('dts-hd', source)
            self.check_type_iv(path, source, 4, len(units))
            self.reject_pack('dts', source)
            self.reject_pack('dts-compatible', source)

    def test_compatible_selection(self):
        # Two independent stereo programmes with distinct subband amplitudes.
        a, b, _ = core_track(self.root / 'core-varying.dts').samples
        cores = [a, b]
        both = packet(cores, order=(1, 0)) + packet(cores)
        catalog = self.root / 'programmes.dts'
        catalog.write_bytes(both)
        entries = subprocess.check_output([streams, 'inspect', 'dts', catalog]).splitlines()
        for line, order in zip(entries, ([1, 0], [0, 1])):
            info = json.loads(line)
            self.assertEqual([p['compatible_core']['asset'] for p in info['presentations']], [0, 1])
            self.assertEqual([a['index'] for a in info['assets'] if a['core_sync_present']], order)
        for i, core in enumerate(cores):
            path, _ = self.carrier('dts-compatible', both, '--presentation', str(i))
            chosen = path.read_bytes()
            path, _ = self.carrier('dts', core * 2)
            self.assertTrue(chosen == path.read_bytes())
        opts = ('--presentation', '0')
        for data in (packet(cores, links=(1, 0)), packet([a], sync=False),
                     packet([a], links=(None,)), packet([a], declared=len(a) - 1),
                     packet([a[:10]]), packet([a], rate=44100)):
            self.reject_pack('dts-compatible', both + data, *opts)
        self.reject_pack('dts-compatible', both, '--presentation', '2')

    def test_compatible_spans(self):
        opts = ('--presentation', '0')
        a, b, c = core_track(self.root / 'core-span-1024.dts').samples
        longer = core_track(self.root / 'core-span-2048.dts').samples[0]
        first, last = split_core(a, 2, cuts=(4,))
        middle = split_core(longer, 4, cuts=(8, 64, 320), inherit=True)
        source = first + last + b''.join(middle) + b''.join(split_core(c, 2))
        ref, _ = self.carrier('dts', a + longer + c)
        expected = ref.read_bytes()
        path, actual = self.carrier('dts-compatible', source, *opts, physical_aus=8)
        self.assertEqual((actual['periods'], actual['carrier_frames']), (3, 4096))
        self.assertEqual(path.read_bytes(), expected)

        # The first programme mixes both assets, yet declares only asset 1
        # as compatible. The wire order reverses between the two pieces.
        # Split inside the coded bands so both halves differ by programme.
        parts = tuple(zip(core_parts(a, 2, cuts=(64,)), core_parts(b, 2, cuts=(64,))))

        def together(i, link):
            return multiplex(parts[i], order=(i, 1 - i), masks=(3, 1), links=(link, 0))

        data = together(0, 1) + together(1, 1)
        for index, core in enumerate((b, a)):
            path, actual = self.carrier('dts-compatible', data, '--presentation', str(index), physical_aus=2)
            self.assertEqual(actual['access_units'], 1)
            chosen = path.read_bytes()
            ref, _ = self.carrier('dts', core)
            self.assertEqual(chosen, ref.read_bytes())
        self.reject_pack('dts-compatible', together(0, 1) + together(1, 0), *opts)
        for broken in (first, last, first + first, first + a, source + first):
            self.reject_pack('dts-compatible', broken, *opts)
        # IEC 61937 types I–III have no period for a 4096-sample frame.
        wide = core_track(self.root / 'core-span-4096.dts').samples[0]
        self.reject_pack('dts-compatible', b''.join(split_core(wide, 8)), *opts)
        # Table 5-5 SFREQ=12. Eight 512-tick AUs at 48 kHz also describe
        # a type III frame of 2048 samples on a 24 kHz Core clock.
        low_rate = bytearray(longer)
        low_rate[8] &= ~4
        data = b''.join(split_core(low_rate, 8, rate=24000))
        ref, _ = self.carrier('dts', low_rate)
        expected = ref.read_bytes()
        path, actual = self.carrier('dts-compatible', data, *opts, physical_aus=8)
        self.assertEqual((actual['carrier_rate_hz'], actual['carrier_frames']), (24000, 2048))
        self.assertEqual(path.read_bytes(), expected)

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
