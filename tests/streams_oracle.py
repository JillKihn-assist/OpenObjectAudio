# SPDX-License-Identifier: Apache-2.0
"""Compare packed carriers and DTS Core PCM against FFmpeg 9.1. Requires ooa_streams built with DTS decoding.

python3 -B tests/streams_oracle.py build/ooa_streams --ffmpeg /path/to/ffmpeg
"""

import argparse
import json
import struct
import subprocess
import tempfile
from pathlib import Path


def encode(ffmpeg, fmt, rate, channels, frames, kbps=None):
    layout = {1: 'mono', 2: 'stereo', 4: 'quad(side)', 5: '5.0(side)', 6: '5.1(side)'}[channels]
    tones = '|'.join(f'0.2*sin(2*PI*{f}*t)' for f in (437, 659, 337, 59, 907, 1201)[:channels])
    signal = f'aevalsrc={tones}:s={rate}:c={layout},atrim=end_sample={frames}'
    bitrate = ['-b:a', f'{kbps}k'] if kbps else []
    codec = 'dca' if fmt == 'dts' else fmt
    return subprocess.check_output([*ffmpeg, '-f', 'lavfi', '-i', signal, '-c:a', codec,
                                    '-strict', '-2', *bitrate, '-f', fmt, 'pipe:1'])


def worker(tool, fmt, data, action='pack', reject=False, options=()):
    with tempfile.TemporaryDirectory() as directory:
        src = Path(directory) / ('input.' + fmt)
        dst = Path(directory) / ('output.iec' if action == 'pack' else 'output.f32le')
        src.write_bytes(data)
        result = subprocess.run([tool, action, fmt, src, dst, *options], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE if reject else None)
        if reject:
            if result.returncode <= 0 or dst.exists():
                raise AssertionError(f'{fmt} accepted oversized payload or left output')
            print(f'{fmt} oversized payload rejected')
            return
        result.check_returncode()
        if action == 'decode':
            return dst.read_bytes(), json.loads(result.stdout)
        return dst.read_bytes()


def exact(label, actual, expected, size):
    if len(expected) != size or actual != expected:
        at = next((i for i, (a, b) in enumerate(zip(actual, expected)) if a != b), None)
        raise AssertionError(f'{label}: first difference {at}, OOA {len(actual)}, '
                             f'FFmpeg {len(expected)}, expected {size} bytes')
    print(f'{label}: {size} bytes exact')


def compare_core_pcm(ff, data, raw, frames, roles, label):
    count = len(roles)
    signal_samples, sub_samples, peak = 0, 0, 0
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
    return signal_samples, sub_samples, peak


def compare(tool, ffmpeg):
    def reference(fmt, data):
        return subprocess.check_output([*ffmpeg, '-f', fmt, '-i', 'pipe:0', '-c:a', 'copy',
                                        '-f', 'spdif', 'pipe:1'], input=data)

    # AC-3 and E-AC-3 encoders add 256 samples of delay.
    for rate in (32000, 44100, 48000):
        raw = encode(ffmpeg, 'ac3', rate, 2, 3072 - 256, 448)
        exact(f'AC-3 {rate} Hz', worker(tool, 'ac3', raw), reference('ac3', raw), 2 * 6144)
    for blocks, kbps in ((6, 640), (3, 1500), (2, 3072), (1, 6140)):
        # FFmpeg 9.1 sets convsync every six short syncframes. With 2 or 3
        # blocks per frame only the first AU in a pair starts on that flag.
        count = 1 if blocks in (2, 3) else 2
        raw = encode(ffmpeg, 'eac3', 48000, 2, count * 1536 - 256, kbps)
        if (1, 2, 3, 6)[(raw[4] >> 4) & 3] != blocks:
            raise AssertionError(f'unexpected E-AC-3 block count at {kbps} kbit/s')
        exact(f'E-AC-3 {blocks} blocks/frame', worker(tool, 'eac3', raw), reference('eac3', raw), count * 24576)
    joc = Path(__file__).with_name('c_api_room.ec3').read_bytes()
    exact('E-AC-3 JOC', worker(tool, 'eac3', joc), reference('eac3', joc), 24576)

    for rate, channels, kbps in ((32000, 1, 384), (44100, 2, 768), (48000, 6, 1509)):
        raw = encode(ffmpeg, 'dts', rate, channels, 3072, kbps)
        label = f'DTS {rate} Hz {channels} ch'
        exact(label, worker(tool, 'dts', raw), reference('dts', raw), 6 * 2048)
        pcm, info = worker(tool, 'dts', raw, 'decode')
        roles = ['FC'] if channels == 1 else ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'][:channels]
        if (info['sample_rate'], info['frames'], info['speakers']) != (rate, 3072, roles):
            raise AssertionError(f'{label} unexpected output format {info}')
        primary, lfe, peak = compare_core_pcm(ffmpeg, raw, pcm, 3072, roles, label)
        print(f'{label} PCM: {primary} primary samples exact, {lfe} LFE samples, peak {peak:g} Q23 units')

    # FFmpeg can emit these streams without the required inter-burst gap or
    # preamble. Neither is a complete IEC 61937 carrier for this profile.
    worker(tool, 'eac3', encode(ffmpeg, 'eac3', 48000, 2, 3072 - 256, 6141), reject=True)
    worker(tool, 'dts', encode(ffmpeg, 'dts', 48000, 2, 3072, 1536), reject=True)

    for rate, samples in ((44100, 40), (48000, 40), (88200, 80), (96000, 80),
                          (176400, 160), (192000, 160)):
        # AU 49 makes FFmpeg emit period two. OOA also flushes the partial third.
        raw = encode(ffmpeg, 'truehd', rate, 2, 49 * samples)
        cut = 0
        for _ in range(48):
            cut += 2 * (int.from_bytes(raw[cut:cut + 2], 'big') & 0xfff)
        ref = reference('truehd', raw)
        label = f'TrueHD {rate} Hz'
        exact(label + ' 48 AU', worker(tool, 'truehd', raw[:cut]), ref, 2 * 61440)
        full = worker(tool, 'truehd', raw)
        if len(full) != 3 * 61440:
            raise AssertionError(f'{label} missing final MAT period')
        exact(label + ' 49 AU prefix', full[:len(ref)], ref, 2 * 61440)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    compare(args.tool.resolve(), [args.ffmpeg, '-nostdin', '-v', 'error', '-xerror'])
