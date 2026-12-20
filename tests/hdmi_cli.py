# SPDX-License-Identifier: Apache-2.0
"""Synthetic E-EDID and IEC files. No system enumeration or playback."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from uuid import UUID

from truehd_eight import surround
from truehd_probe import stereo


def block(data):
    body = data.ljust(127, b'\0')
    return body + bytes([-sum(body) & 255])


def edid(*extensions, count=None):
    base = bytearray(127)
    base[:8] = bytes.fromhex('00 ff ff ff ff ff ff 00')
    base[18:20] = bytes([1, 4])
    base[126] = len(extensions) if count is None else count
    return block(base) + b''.join(extensions)


def cta(hex_data, offset=None):
    data = bytes.fromhex(hex_data)
    return block(bytes([2, 3, 4 + len(data) if offset is None else offset, 0x40]) + data)


def displayid(hex_data, version=0x20, *, corrupt=False, product=2, extra=0):
    payload = bytes.fromhex(hex_data)
    section = bytes([version, len(payload), product, extra]) + payload
    return block(b'\x70' + section + bytes([(-sum(section) & 255) ^ corrupt]))


class Hdmi(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.display = self.root / 'display.bin'

    def carrier(self, codec, data):
        source = self.root / 'input.bin'
        source.write_bytes(data)
        target = self.root / f'{codec}.iec'
        subprocess.run([streams, 'pack', codec, source, target], check=True, capture_output=True)
        return target

    def report(self, *args, status=0):
        process = subprocess.run([hdmi, *args], capture_output=True, timeout=10)
        self.assertEqual(process.returncode, status, process.stderr)
        if status:
            self.assertFalse(process.stdout)
            return
        info = json.loads(process.stdout)
        self.assertEqual(info['passthrough'], 'untested')
        self.assertNotIn('devices', info)
        self.assertNotIn('endpoints', info)
        return info

    def inspect(self, data, *args, status=0):
        self.display.write_bytes(data)
        return self.report('--edid', self.display, *args, status=status)

    def test_dolby_flags(self):
        # The third byte changes the PCM/hash declarations. 0x02 alone
        # cannot enable PCM and the JOC bits belong to a separate codec.
        info = self.inspect(edid(cta('2f 670400 670401 670402 677e03 570403')))
        self.assertNotIn('input', info)
        self.assertNotIn('sad_match', info)
        self.assertIsNone(info['edid']['dolby_mat_pcm_48khz_only'])
        *mat, ddp = info['edid']['descriptors']
        self.assertEqual([(m['truehd'], m['object_and_channel_pcm'], m['pcm_hash_required']) for m in mat],
                         [(True, False, None), (True, True, True), (True, False, None), (True, True, False)])
        self.assertEqual(mat[-1]['rates_hz'], [44100, 48000, 88200, 96000, 176400, 192000])
        self.assertEqual((ddp['format'], ddp['joc'], ddp['joc_acmod28']), ('eac3', True, True))

    def test_dolby_pcm_only(self):
        track = self.carrier('truehd', stereo())
        # Only extended tag 0x11 with the Dolby OUI identifies a vendor audio block.
        main = cta('23 670403 e6 01 46d000 70 01 e6 11 123456 70 01')
        for bit, expected in ((0, 'format_rate'), (1, 'mat_pcm_only')):
            info = self.inspect(edid(main, cta(f'e6 11 46d000 70 0{bit}')), track)
            self.assertEqual(info['sad_match'], expected)
            self.assertEqual(info['edid']['dolby_mat_pcm_48khz_only'], bool(bit))
            self.assertEqual(info['edid']['descriptors'][0]['truehd'], not bit)
            self.assertEqual(info['input']['source_rate_hz'], 48000)
            self.assertEqual(info['input']['carrier_rate_hz'], 192000)
            self.assertIsNone(info['input']['source_channels'])
        self.assertEqual(self.inspect(edid(cta('23 674000')), track)['sad_match'], 'rate_mismatch')

    def test_displayid_cta_audio(self):
        track = self.carrier('truehd', stereo())
        # A vendor block with SAD-like bytes, followed by a CTA data block collection.
        for version in (0x13, 0x20, 0x21):
            vendor = '7f' if version == 0x13 else '7e'
            section = displayid(vendor + ' 00 04 23 670400 81 00 07 26 675403 570401 00 00', version)
            result = self.inspect(edid(section), track)
            self.assertEqual(result['sad_match'], 'format_rate')
            self.assertEqual((result['edid']['cta_blocks'], result['edid']['displayid_cta_blocks']), (0, 1))
            self.assertFalse(result['edid']['basic_audio'])
            mat, ddp = result['edid']['descriptors']
            self.assertEqual((mat['block'], mat['object_and_channel_pcm'], mat['pcm_hash_required']),
                             (1, True, False))
            self.assertTrue(ddp['joc'])
        # A vendor-specific restriction in either collection applies to the whole receiver.
        limited = 'e6 11 46d000 70 01'
        for mixed, source in ((edid(cta('23 670403'), displayid('81 00 07 ' + limited)), 1),
                              (edid(cta(limited), displayid('81 00 04 23 670403')), 2)):
            result = self.inspect(mixed, track)
            self.assertEqual(result['sad_match'], 'mat_pcm_only')
            self.assertEqual(result['edid']['descriptors'][0]['block'], source)
            self.assertFalse(result['edid']['descriptors'][0]['truehd'])
        self.inspect(edid(cta('e6 11 46d000 70 00'), displayid('81 00 07 ' + limited)), status=1)

    def test_displayid_continuation(self):
        track = self.carrier('truehd', stereo())
        first = displayid('81 00 04 23 670403' + ' 00' * 114, extra=1)
        second = displayid('81 00 07 e6 11 46d000 70 01', product=0)
        self.assertEqual(self.inspect(edid(first, second), track)['sad_match'], 'mat_pcm_only')
        self.inspect(edid(first), track, status=1)
        self.inspect(edid(first, displayid('81 00 04 23 670403')), track, status=1)

    def test_displayid_boundaries(self):
        # All outer EDID checksums are valid. Each embedded length is local to its container.
        for section in (displayid('81 00 04 23 670403', corrupt=True), block(bytes.fromhex('70 20 7a')),
                        displayid('81 00'), displayid('81 00 05 23 670403'),
                        displayid('81 00 03 23 6704 7e 00 01 03'),
                        displayid('00 00 00 81 00 04 23 670403')):
            with self.subTest(prefix=section[:14].hex()):
                self.inspect(edid(section), status=1)
        # The override would reconcile the file length, but is only legal in the first CTA extension.
        self.inspect(edid(displayid('81 00 03 e2 78 02'), cta('23 670403'), count=1), status=1)

    def test_single_descriptor_must_match(self):
        track = self.carrier('eac3', Path(__file__).with_name('c_api_room.ec3').read_bytes())
        # 48 kHz stereo and 44.1 kHz 7.1 cannot jointly describe 48 kHz 5.0.
        split = edid(cta('23 510403'), cta('23 570203'))
        self.assertEqual(self.inspect(split, track)['sad_match'], 'channels_mismatch')
        full = edid(cta('e2 78 02 23 510403'), cta('23 540400'), count=1)
        result = self.inspect(full, track)
        self.assertEqual(result['edid']['descriptors'][1]['block'], 2)
        self.assertEqual(result['sad_match'], 'format_rate_channels')
        self.assertFalse(result['edid']['descriptors'][1]['joc'])
        self.assertEqual(self.inspect(edid(), track)['sad_match'], 'unknown')
        # A DTD, a non-CTA extension and basic audio alone cannot declare DD+.
        empty = edid(cta('23 570403', offset=4), block(bytes.fromhex('70 03 08 40 23 570403')))
        self.assertEqual(self.inspect(empty, track)['sad_match'], 'not_declared')

    def test_dts_programme_rate(self):
        # DTS SAD with all seven CTA rates. 16 kHz has no corresponding bit.
        receiver = edid(cta('23 3f7fff'))
        core = bytearray.fromhex('7ffe8001fc3c3ff0b5e00138') + bytes(1012)
        for rate_code, extension, rate, match in ((13, 0, 48000, 'format_rate_channels'),
                                                  (2, 0, 16000, 'rate_mismatch'),
                                                  (13, 0x50, None, 'format_only')):  # X96
            core[8] = (core[8] & 0xc3) | (rate_code << 2)
            core[10] = extension
            track = self.carrier('dts', core)
            info = self.inspect(receiver, track)
            self.assertEqual(info['input']['source_rate_hz'], rate)
            self.assertEqual(info['sad_match'], match)
            track.unlink()

    def test_invalid_blocks_and_input(self):
        good = edid(cta('23 670401'))
        for data in (b'', good[:128], good + bytes(128), good[:-1], good[:-1] + bytes([good[-1] ^ 1]),
                     block(bytes(127)), edid(cta('', offset=128)), edid(cta('', offset=2)),
                     edid(cta('23 6704')), edid(cta('22 6704')), edid(cta('23 e70403')),
                     edid(cta('23 670003')), edid(cta('e5 11 46d000 70')),
                     edid(cta('23 670403 e2 78 02')), edid(cta('e2 78 02')),
                     edid(cta('e6 11 46d000 70 01'), cta('e6 11 46d000 70 00'))):
            with self.subTest(length=len(data), prefix=data[128:140].hex()):
                self.inspect(data, status=1)
        self.inspect(good, self.display, status=1)  # The second file must also be valid IEC.

    def test_wasapi_mat_subformats(self):
        # Microsoft 96 kHz TrueHD examples, including little-endian GUIDs.
        track = self.carrier('truehd', surround(rate=1))
        before = track.read_bytes()
        for version, subtype in (('1.0', '0000000c'), ('2.0', '0000010c'), ('2.1', '0000030c')):
            info = self.report('--wasapi-format', track, '96000', '0x63f', '--mat-version', version)
            self.assertEqual(info['input']['format'], 'truehd')
            self.assertEqual(info['requested']['mat_version'], version)
            raw = bytes.fromhex(info['requested']['wave_format_hex'])
            guid = UUID(subtype + '-0cea-0010-8000-00aa00389b71')
            self.assertEqual(struct.unpack('<HHIIHHHHI16sIII', raw),
                             (0xfffe, 8, 192000, 3072000, 16, 16, 34, 16, 0x63f, guid.bytes_le, 96000, 8, 0))
        self.assertEqual(track.read_bytes(), before)
        ddp = self.carrier('eac3', Path(__file__).with_name('c_api_room.ec3').read_bytes())
        self.report('--wasapi-format', ddp, '48000', '0x37', '--mat-version', '2.0', status=2)
        self.report('--wasapi-format', track, '96000', '0x63f', '--mat-version', '3.0', status=2)
        self.report('--wasapi-format', track, '96000', '0x7ff', '--mat-version', '2.1', status=2)


if __name__ == '__main__':
    hdmi, streams = sys.argv[1:]
    unittest.main(argv=[sys.argv[0]])
