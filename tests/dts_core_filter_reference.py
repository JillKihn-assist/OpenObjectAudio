# SPDX-License-Identifier: Apache-2.0
"""Compare native 32-band Core synthesis with FFmpeg's integer decoder."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile


def frame(perfect, scales, sample):
    """One mono 48 kHz frame, two subframes of eight subband samples each."""
    # TS 102 114 Tables 5-1 and 5-21. Normal frame, 512 bytes, 384 kb/s,
    # 24-bit PCM, 32 active bands, linear scale and allocation indices.
    bits = f'{0x7ffe8001:032b}1111110{15:07b}{511:014b}{0:06b}{13:04b}{10:05b}'
    bits += '0' * 12 + f'1{perfect}{7:04b}00{6:03b}' + '0' * 6
    bits += f'{1:04b}000{30:05b}{31:05b}00000{5:03b}{6:03b}' + '1' * 24
    for start in (0, 8):
        # Tables 5-28/29, C.3.2. ABITS=2 has unit dequantization step.
        # Two base-five codes carry all eight samples of a band, low digit first.
        bits += '0' * (5 + 32) + '00010' * 32
        bits += ''.join(f'{index:06b}' for index in scales)
        for band in range(32):
            for offset in (start, start + 4):
                code = sum((sample(offset + i, band) + 2) * 5**i for i in range(4))
                bits += f'{code:010b}'
        bits += '1' * 16  # DSYNC
    return int(bits.ljust(512 * 8, '0'), 2).to_bytes(512, 'big')


def vectors():
    for perfect in (0, 1):
        for scale in (43, 52, 56, 60):
            for band in range(32):
                label = f'FILTS={perfect} scale={scale} band={band}'
                yield label, frame(perfect, [scale] * 32, lambda t, k, b=band: int(t == 0 and k == b))

    # The first five D.1.1 entries below sum to 2^22. Move one Q23 unit
    # either side of the headroom threshold using the sixth band.
    scales = [59, 48, 42, 36, 7] + [0] * 27
    for delta in (-1, 0, 1):
        pulse = [1] * 5 + [delta] + [0] * 26
        yield f'headroom {delta:+d}', frame(1, scales, lambda t, k, p=pulse: p[k] if t == 0 else 0)

    # Keep nonzero history through FILTS changes. Four adjacent full-scale
    # bands also exercise saturation before the eight-point transform.
    def dense(t, k):
        return ((t + 3) * (k + 1) + k // 4) % 5 - 2

    for i, scale in enumerate((43, 51, 55, 62, 49)):
        yield f'switch {i}', frame(i % 2, [scale] * 32, dense)
    yield 'positive saturation', frame(1, [62] * 32, lambda t, k: 2 if t == 0 else 0)
    yield 'tail', frame(0, [0] * 32, lambda t, k: 0)


def compare(tool, ffmpeg):
    labels, frames = zip(*vectors())
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'synthesis.dts'
        dst = Path(tmp) / 'native.f32le'
        src.write_bytes(b''.join(frames))
        info = json.loads(subprocess.check_output([tool, 'decode', 'dts-core', src, dst]))
        actual = dst.read_bytes()
        reference = subprocess.check_output([
            ffmpeg, '-v', 'error', '-xerror', '-flags', '+bitexact', '-f', 'dts', '-i', src,
            '-f', 's32le', '-'])

    count = 512 * len(frames)
    if info['backend_profile'] != 'native_core' or info['speakers'] != ['FC']:
        raise AssertionError(f'unexpected Core presentation {info}')
    if len(actual) != count * 4 or len(reference) != count * 4:
        raise AssertionError(f'expected {count} samples, got {len(actual)//4} and {len(reference)//4}')
    for index, ((value,), (expected,)) in enumerate(zip(struct.iter_unpack('<f', actual),
                                                        struct.iter_unpack('<i', reference))):
        if value != expected / 2**31:
            label = labels[index // 512]
            raise AssertionError(f'{label} sample {index % 512}: {value * 2**23} vs {expected / 256} Q23')
    print(f'DTS Core synthesis: {count} samples exact')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    compare(args.tool.resolve(), args.ffmpeg)
