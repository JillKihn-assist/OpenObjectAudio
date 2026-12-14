# SPDX-License-Identifier: Apache-2.0
"""Self-contained 5.1 DTS Express tone and LFE routing test (TS 102 114 §9)."""
from binascii import crc_hqx
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def extension_header():
    # One 4096-sample ExSS 0, one 24-bit 48 kHz asset, coding mode 2 (LBR).
    fields = [(32, 0x64582025), (11, 0), (8, 35), (16, 4095),
              (1, 1), (2, 2), (3, 7), (7, 0), (1, 1), (8, 1), (1, 0),
              (16, 4059), (9, 15), (3, 0), (3, 0), (5, 23), (4, 12), (8, 5),
              (1, 1), (1, 0), (1, 1), (2, 0), (4, 15), (3, 0), (2, 0),
              (2, 2), (14, 4059), (1, 1), (2, 0)]
    bits = ''.join(f'{value:0{width}b}' for width, value in fields)
    header = int(bits.ljust(34 * 8, '0'), 2).to_bytes(34, 'big')
    return header + struct.pack('>H', crc_hqx(header[5:], 0xffff))


def access_unit():
    def le(value, width):
        return f'{value:0{width}b}'[::-1]

    def chunk(kind, bits):
        payload = int(bits[::-1], 2).to_bytes((len(bits) + 7) // 8, 'little')
        return bytes((kind, len(payload))) + payload

    rate = 384000
    config = struct.pack('>IBB', 0x0a801921, 2, 12) + struct.pack(
        '<HHBBHH', 15, 0x0801, 0x17, (rate >> 16) * 17, rate & 65535, rate & 65535)
    header = struct.pack('>BH', 0x84, 4096 - 36 - len(config) - 3)
    # Table 9-53. Eight positive and eight negative deltas at 750 Hz.
    lfe = le(0x800000 + 1000000, 24) + le(95, 8)
    for i in range(64):
        lfe += le((15 if i % 2 else 16) + (32 if i % 16 >= 8 else 0), 6)
    # §9.6.2.3. Successive frequency steps of 64, each routed to one channel.
    tones = ''.join('010001' + le(5, 4) + le(i, 3) + '0000000000' for i in range(5))
    data = chunk(10, lfe) + chunk(14, le(37, 6) * 6) + chunk(21, tones + '011010')
    fill = 4096 - 36 - len(config) - len(header) - 2 - len(data) - 3
    data += struct.pack('>BH', 0x80, fill) + bytes(fill)
    checksum = struct.pack('>H', (sum(header) + sum(data)) & 0xffff)
    return extension_header() + config + header + checksum + data


def check(tool):
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / 'test.dts'
        target = Path(directory) / 'test.f32le'
        source.write_bytes(access_unit() * 8)
        info = json.loads(subprocess.check_output([tool, 'decode', 'dts', source, target]))
        samples = list(struct.iter_unpack('<6f', target.read_bytes()))
    if (info['backend_profile'] != 'express' or info['fallback_units'] or info['sample_rate'] != 48000
            or info['speakers'] != ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'] or len(samples) != 8 * 4096):
        raise AssertionError(info)
    # Compare the six frequency bins over one period after filter warmup.
    bins = (32, 64, 160, 4, 96, 128)
    for channel, plane in enumerate(zip(*samples[-4096:])):
        power = []
        for k in bins:
            c = 2 * math.cos(2 * math.pi * k / 4096)
            a = b = 0.
            for sample in plane:
                a, b = sample + c * a - b, a
            power.append(a * a + b * b - c * a * b)
        if not power[channel] > max(1., *power[:channel], *power[channel + 1:]):
            raise AssertionError((info['speakers'][channel], power))


if __name__ == '__main__':
    check(sys.argv[1])
