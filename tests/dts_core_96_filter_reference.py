# SPDX-License-Identifier: Apache-2.0
"""Compare native 64-band synthesis with integer DTS 96/24 decoding."""

import argparse
import binascii
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from dts_core_filter_reference import frame as core_frame


def frame(scales, sample, perfect=0):
    """Mono Core with an embedded 512-byte X96 extension, 16 blocks at 96 kHz."""
    core = bytearray(core_frame(perfect, scales[:32], sample))
    # TS 102 114 Table 5-1. Increase FSIZE from 511 to 1023 and RATE from
    # 10 to 15 (768 kb/s). The aligned extension starts at byte 512.
    core[6] |= 0x20
    core[9] |= 0xa0
    core[10] |= (2 << 5) | (1 << 4)  # EXT_AUDIO_ID=X96, EXT_AUDIO present

    # Tables 6-1, 6-4 and 6-8. Revision 8 starts at band 32. End at 63,
    # with linear scale and allocation fields and block-coded samples.
    bits = f'{0x1d95f262:032b}{511:012b}{8:04b}'
    bits += f'0{63:06b}000{5:03b}{7:03b}' + '1' * 12
    for start in (0, 8):
        # ABITS96=3 and Core ABITS=2 use the same five-level quantizer.
        bits += '0' * 32 + '011' * 32
        bits += ''.join(f'{scale:06b}' for scale in scales[32:])
        for band in range(32, 64):
            for offset in (start, start + 4):
                code = sum((sample(offset + j, band) + 2) * 5**j for j in range(4))
                bits += f'{code:010b}'
        bits += '1' * 16  # DSYNC
    return bytes(core) + int(bits.ljust(512 * 8, '0'), 2).to_bytes(512, 'big')


def vectors():
    # One impulse covers all 1024 taps before the next band is excited.
    for scale, sign in ((45, 1), (60, -1)):
        for band in range(64):
            label = f'scale={scale} band={band}'
            yield label, frame([scale] * 64, lambda t, k, b=band, s=sign: s if t == 0 and k == b else 0)

    # Split the 2^22 headroom threshold across the Core/X96 boundary.
    scales = [0] * 64
    scales[29:34] = [59, 48, 42, 36, 7]
    for delta in (-1, 0, 1):
        pulse = [0] * 64
        pulse[29:35] = [1] * 5 + [delta]
        yield f'headroom {delta:+d}', frame(scales, lambda t, k, p=pulse: p[k] if t == 0 else 0)

    def mixed(t, k):
        return ((k + 1) * (t + 3) + k // 4) % 5 - 2

    # FILTS selects the 32-band bank only. Keep both halves active across
    # changes, including clipped inputs and a tail in the following frame.
    for i, scale in enumerate((38, 51, 51, 55, 62, 47)):
        yield f'mixed {i}', frame([scale] * 64, mixed, i % 2)
    yield 'late high band', frame([61] * 64, lambda t, k: int(t == 15 and k == 63))
    yield 'tail', frame([0] * 64, lambda t, k: 0)


def zero_residual():
    """One 96 kHz mono XLL asset referencing the interpolated Core."""
    def pack(size, *fields):
        bits = ''.join(f'{value:0{width}b}' for value, width in fields)
        return int(bits.ljust(size * 8, '0'), 2).to_bytes(size, 'big')

    def crc(data):
        return data + binascii.crc_hqx(data, 0xffff).to_bytes(2, 'big')

    # TS 102 114 Tables 8-1 and 8-4. Residual bit clear, two 512-sample
    # segments. The second segment reuses zero-width linear allocations.
    common = pack(8, (0, 4), (13, 8), (15, 5), (31, 16), (0, 4), (1, 4),
                  (9, 4), (7, 5), (0, 2), (0, 1), (7, 5))
    channel = pack(7, (8, 10), (0, 4), (0, 1), (23, 5), (23, 5), (13, 4), (0, 4),
                   (1, 1), (0, 1), (1, 1), (1, 1), (1, 8), (0, 7))
    navi = crc(bytes((1, 0)))
    xll = bytes.fromhex('41a29547') + crc(common) + crc(channel) + navi + bytes.fromhex('0000800000')

    # Tables 7-2 and 7-5..7. The component mask includes Core, X96 and XLL.
    asset = pack(14, (13, 9), (0, 6), (23, 5), (13, 4), (0, 8), (1, 1), (1, 1), (0, 2),
                 (1, 4), (0, 7), (0x205, 12), (31, 16), (1, 1), (1, 4), (0, 5), (0, 1),
                 (0, 16), (0, 3), (0, 2))
    header = pack(25, (0, 3), (31, 8), (63, 16), (1, 1), (2, 2), (0, 3), (0, 1), (0, 6),
                  (1, 1), (1, 8), (0, 1), (31, 16), (int.from_bytes(asset, 'big'), 112),
                  (1, 1), (0, 5))
    return bytes.fromhex('6458202500') + crc(header) + xll


def compare(tool, ffmpeg, cases, mode='dts-96-24'):
    labels, frames = zip(*cases)
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'x96.dts'
        dst = Path(tmp) / 'native.f32le'
        src.write_bytes(b''.join(frames))
        info = json.loads(subprocess.check_output([tool, 'decode', mode, src, dst]))
        actual = dst.read_bytes()
        reference = subprocess.check_output([
            ffmpeg, '-v', 'error', '-xerror', '-flags', '+bitexact', '-f', 'dts', '-i', src,
            '-f', 's32le', '-'])

    count = 1024 * len(frames)
    backend = 'native_96_24' if mode == 'dts-96-24' else 'native_xll_core'
    if (info['backend_profile'] != backend or info['sample_rate'] != 96000
            or info['speakers'] != ['FC'] or info['frames'] != count):
        raise AssertionError(f'unexpected X96 presentation {info}')
    if len(actual) != count * 4 or len(reference) != count * 4:
        raise AssertionError(f'expected {count} samples, got {len(actual)//4} and {len(reference)//4}')
    for index, ((value,), (expected,)) in enumerate(zip(struct.iter_unpack('<f', actual),
                                                        struct.iter_unpack('<i', reference))):
        if value != expected / 2**31:
            label = labels[index // 1024]
            raise AssertionError(f'{label} sample {index % 1024}: {value * 2**23} vs {expected / 256} Q23')
    print(f'{mode}: {count} samples exact')
    return actual


def paired_presentations(tool, ffmpeg):
    # Keep the same nonzero low bands. Only 96/24 playback should respond
    # to changing the upper bands when the XLL residual is zero.
    xll = zero_residual()
    outputs = []
    for limit in (32, 64):
        au = frame([43] * 64, lambda t, k, end=limit: (t + k) % 5 - 2 if k < end else 0)
        label = f'{limit} active bands'
        lossy = compare(tool, ffmpeg, [(label, au)] * 4)
        lossless = compare(tool, ffmpeg, [(label, au + xll)] * 4, 'dts-xll-core')
        outputs.append((lossy, lossless))
    (low, low_xll), (full, full_xll) = outputs
    if low == full or low_xll != low or full_xll != low:
        raise AssertionError('X96 correction changed the XLL reference or had no effect on 96/24')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    compare(args.tool.resolve(), args.ffmpeg, vectors())
    paired_presentations(args.tool.resolve(), args.ffmpeg)
