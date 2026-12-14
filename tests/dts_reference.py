# SPDX-License-Identifier: Apache-2.0
"""Verify the DTS decoder against pre-encode PCM from fixtures/dts_reference.rs.

python3 -B tests/dts_reference.py build/ooa_streams /path/to/vectors
"""

import argparse
import json
import struct
import subprocess
import tempfile
from pathlib import Path


WAV_51 = ('FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs')
WAV_71 = ('FL', 'FR', 'FC', 'LFE', 'Lsr', 'Rsr', 'Lss', 'Rss')
WAV_714 = WAV_71 + ('TFL', 'TFR', 'TBL', 'TBR')


def compare(tool, directory, name, source_roles, *, reference=None, units=24, bed=False):
    mode = 'dts-bed' if bed else 'dts'
    reference = reference or name
    profile = 'hd_ma_x' if name.startswith('x_') else 'hd_ma'
    with tempfile.TemporaryDirectory() as work:
        output = Path(work) / 'decoded.f32le'
        info = json.loads(subprocess.check_output(
            [tool, 'decode', mode, directory / f'{name}.dts', output]))
        actual = output.read_bytes()

    channels = len(source_roles)
    fields = dict(format='f32le', sample_rate=48000, access_units=units, frames=units * 512,
                  channels=channels, backend_profile=profile, fallback_units=0,
                  height_units=units if source_roles == WAV_714 else 0)
    roles = info['speakers']
    if sorted(roles) != sorted(source_roles) or any(info.get(k) != v for k, v in fields.items()):
        raise AssertionError(f'{name} unexpected presentation {info}')

    pcm = (directory / f'{reference}.s32le').read_bytes()
    size = fields['frames'] * channels * 4
    if len(pcm) != size or len(actual) != size:
        raise AssertionError(f'{name} expected {size} bytes, source {len(pcm)}, output {len(actual)}')
    order = [source_roles.index(role) for role in roles]
    floats = struct.Struct(f'<{channels}f')
    for frame, row in enumerate(struct.iter_unpack(f'<{channels}i', pcm)):
        expected = floats.pack(*(row[i] / (1 << 31) for i in order))
        offset = frame * floats.size
        decoded = actual[offset:offset + floats.size]
        if decoded != expected:
            first = next(i for i, pair in enumerate(zip(decoded, expected)) if pair[0] != pair[1])
            raise AssertionError(f'{name} PCM mismatch at frame {frame}, speaker {roles[first // 4]}')
    print(f'{name} {channels} channels, {size} bytes exact')


def access_units(tool, path):
    stream = path.read_bytes()
    lines = subprocess.check_output([tool, 'inspect', 'dts', path]).splitlines()
    units = [stream[u['offset']:u['offset'] + u['bytes']] for u in map(json.loads, lines)]
    if len(units) != 24 or b''.join(units) != stream:
        raise AssertionError(f'{path} unexpected access-unit boundaries')
    return units


def reject(tool, label, units):
    with tempfile.TemporaryDirectory() as work:
        src = Path(work) / f'{label}.dts'
        dst = Path(work) / 'decoded.f32le'
        src.write_bytes(b''.join(units))
        result = subprocess.run([tool, 'decode', 'dts', src, dst], capture_output=True)
        if result.returncode != 1 or dst.exists():
            raise AssertionError(f'{label} expected a decode failure with no PCM file, got {result}')
        print(f'{label} rejected, no PCM file')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('directory', type=Path)
    args = parser.parse_args()
    tool = args.tool.resolve()
    for layout, roles in [('51', WAV_51), ('71', WAV_71)]:
        for bits in (16, 24):
            compare(tool, args.directory, f'ma_{layout}_{bits}', roles)
    compare(tool, args.directory, 'x_714_24', WAV_714)
    compare(tool, args.directory, 'x_714_24', WAV_71, reference='x_714_24_fold71', bed=True)
    for exponent in range(1, 9):
        compare(tool, args.directory, f'x_segments_{1 << exponent}', WAV_714,
                reference='x_heights', units=8)

    # AU 12 activates all speakers and depends on the prior Core history.
    x = access_units(tool, args.directory / 'x_714_24.dts')
    ma = access_units(tool, args.directory / 'ma_71_24.dts')
    reject(tool, 'cold-start', x[12:])
    reject(tool, 'missing-heights', x[:12] + [ma[12]] + x[13:])
