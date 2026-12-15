# SPDX-License-Identifier: Apache-2.0
"""Compare native Core synthesis with independent FFmpeg encodes and decodes."""
import argparse
from pathlib import Path
import struct
import subprocess

from streams_oracle import encode, worker


def dual_mono(tool, ff, data, rate):
    # Two distinct tones encoded without SUMF or a header CRC. Keep
    # their original compressed samples and declare A+B on every AU.
    dual = bytearray(data)
    offset = 0
    while offset < len(dual):
        h = dual[offset:offset + 13]
        if h[:4] != bytes.fromhex("7ffe8001") or h[4] & 2 or h[12] & 0x20 or (h[7] & 15) or h[8] >> 6 != 2:
            raise AssertionError("expected independent L/R Core coding")
        dual[offset + 8] = (h[8] & 63) | 0x40
        offset += 1 + (int.from_bytes(h[5:8], 'big') >> 4 & 0x3fff)
    fixed = subprocess.check_output([*ff, '-flags', '+bitexact', '-f', 'dts', '-i', 'pipe:0',
                                     '-f', 'f32le', 'pipe:1'], input=dual)
    for ch, mode in enumerate(('dts-mono-a', 'dts-mono-b')):
        raw, info = worker(tool, mode, dual, 'decode')
        expected = b''.join(fixed[i:i + 4] for i in range(ch * 4, len(fixed), 8))
        if raw != expected or info['sample_rate'] != rate or info['speakers'] != ['FC']:
            raise AssertionError(f'{mode}, {rate} Hz: selected signal differs from reference')
    return len(fixed) // 4


def compare(tool, ffmpeg):
    ff = [ffmpeg, '-nostdin', '-v', 'error']
    layouts = {1: ['FC'], 2: ['FL', 'FR'], 4: ['FL', 'FR', 'Ls', 'Rs'],
               5: ['FL', 'FR', 'FC', 'Ls', 'Rs'], 6: ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']}
    frames = 512 * 16
    signal_samples, sub_samples, mono_samples, peak = 0, 0, 0, 0
    for rate in (32000, 44100, 48000):
        for kbps in (768, 1509):
            for count, roles in layouts.items():
                label = f'{rate} Hz {kbps} kbit/s {roles}'
                data = encode(ff, 'dts', rate, count, frames, kbps)
                if count == 2:
                    mono_samples += dual_mono(tool, ff, data, rate)
                raw, info = worker(tool, 'dts-core', data, 'decode')
                if (info['sample_rate'], info['frames'], info['speakers']) != (rate, frames, roles):
                    raise AssertionError(f'{label}: {info}')
                command = ['-f', 'dts', '-i', 'pipe:0', '-f', 'f32le', 'pipe:1']
                fixed = subprocess.check_output([*ff, '-flags', '+bitexact', *command], input=data)
                if len(raw) != len(fixed) or len(raw) != count * frames * 4:
                    raise AssertionError(f'{label}: wrong number of samples')
                # The fixed-point decoder uses a different LFE filter. The
                # floating-point path uses the D.8 response for this channel.
                if 'LFE' in roles:
                    floating = subprocess.check_output([*ff, '-cpuflags', '0', *command], input=data)
                    if len(floating) != len(raw):
                        raise AssertionError(f'{label}: wrong LFE length')
                for i, ((actual,), (ref,)) in enumerate(zip(struct.iter_unpack('<f', raw),
                                                             struct.iter_unpack('<f', fixed))):
                    role = roles[i % count]
                    if role == 'LFE':
                        value, = struct.unpack_from('<f', floating, 4 * i)
                        error = abs(value - actual) * 2**23
                        if not error <= 2:
                            raise AssertionError(f'{label}: LFE sample {i // count}, {error} Q23 units')
                        peak = max(peak, error)
                        sub_samples += 1
                    elif actual != ref:
                        raise AssertionError(f'{label}: {role} sample {i // count}, {actual} vs {ref}')
                    else:
                        signal_samples += 1
    print(f'30 streams, {signal_samples} primary samples exact, '
          f'{sub_samples} LFE samples with peak difference {peak:g} Q23 units')
    print(f'6 dual-mono streams, {mono_samples} selected A+B samples exact')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    compare(args.tool, args.ffmpeg)
