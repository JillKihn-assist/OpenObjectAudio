# SPDX-License-Identifier: Apache-2.0
"""Verify the DTS decoder against pre-encode PCM from fixtures/dts_reference.rs.

python3 -B tests/dts_reference.py build/ooa_streams /path/to/vectors
"""

import argparse
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from streams_oracle import worker


WAV_51 = ('FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs')
WAV_71 = ('FL', 'FR', 'FC', 'LFE', 'Lsr', 'Rsr', 'Lss', 'Rss')
WAV_714 = WAV_71 + ('TFL', 'TFR', 'TBL', 'TBR')


def compare(tool, directory, name, source_roles, *, reference=None, units=24, bed=False, preroll=0):
    mode = 'dts-bed' if bed else 'dts'
    reference = reference or name
    profile = 'hd_ma_x' if name.startswith('x_') else 'hd_ma'
    with tempfile.TemporaryDirectory() as work:
        output = Path(work) / 'decoded.f32le'
        options = ['--preroll', str(preroll)] if preroll else []
        info = json.loads(subprocess.check_output(
            [tool, 'decode', mode, directory / f'{name}.dts', output, *options]))
        actual = output.read_bytes()

    channels = len(source_roles)
    units -= preroll
    fields = dict(format='f32le', sample_rate=48000, access_units=units, frames=units * 512,
                  channels=channels, backend_profile=profile, fallback_units=0,
                  height_units=units if source_roles == WAV_714 else 0)
    if preroll:
        fields['preroll_units'] = preroll
    roles = info['speakers']
    if sorted(roles) != sorted(source_roles) or any(info.get(k) != v for k, v in fields.items()):
        raise AssertionError(f'{name} unexpected presentation {info}')

    pcm = (directory / f'{reference}.s32le').read_bytes()[preroll * 512 * channels * 4:]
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
    print(f'{name} {channels} channels, preroll {preroll} AUs, {size} bytes exact')


def indexed_units(tool, path):
    stream = path.read_bytes()
    lines = subprocess.check_output([tool, 'inspect', 'dts', path]).splitlines()
    index = [json.loads(line) for line in lines]
    units = [stream[u['offset']:u['offset'] + u['bytes']] for u in index]
    if len(units) != 24 or b''.join(units) != stream:
        raise AssertionError(f'{path} unexpected access-unit boundaries')
    return units, index


def seek_master(tool, library, directory, name, channels):
    packets, index = indexed_units(tool, directory / f'{name}_smooth.dts')
    master = (directory / f'{name}.s32le').read_bytes()
    # The source WAV orders rear before side. Output uses side before rear.
    order = (0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11)[:channels]
    rows = list(struct.iter_unpack(f'<{channels}i', master))
    expected = [tuple(tuple(row[ch] / (1 << 31) for row in rows[i:i+512]) for ch in order)
                for i in range(0, len(rows), 512)]
    seeks = decoded = 0
    with library.dts_reader(input_mode='access_unit', presentation='auto') as reader:
        for begin in range(len(packets)):
            # A continuation requires a later sync. A cold start inside a
            # stream also needs at least one AU to prime the Core filters.
            sync = next((i + entry['assets'][0]['xll_delay_frames'] for i, entry in enumerate(index)
                         if i >= begin and 'xll_sync_offset' in entry['assets'][0]), len(index))
            earliest = max(begin + 1, sync) if begin else sync
            for first in reversed(range(earliest, len(packets))):
                reader.reset(start_sample=first*512, source_byte_offset=index[first]['offset'])
                for packet in packets[begin:first]:
                    reader.preroll(packet)
                seeks += 1
                for i in range(first, len(packets)):
                    consumed, frame = reader.push(packets[i])
                    if consumed != len(packets[i]) or frame is None:
                        raise AssertionError(f'{name} AU {i} missing after preroll {begin}..{first}')
                    with frame:
                        info, details = frame.info(), frame.dts_info()
                        if ((info.start_sample, info.source_byte_offset, info.sample_count)
                                != (i*512, index[i]['offset'], 512)
                                or bool(details.standard_heights) != (channels == 12)
                                or details.compatibility_fallback):
                            raise AssertionError(f'{name} AU {i} unexpected timing or presentation')
                        if tuple(map(tuple, frame.copy().planes)) != expected[i]:
                            raise AssertionError(f'{name} AU {i} differs after preroll {begin}..{first}')
                    decoded += 1
    if seeks < len(packets) or not any('xll_sync_offset' not in u['assets'][0] for u in index):
        raise AssertionError(f'{name} expected full coverage and cross-AU prefetch')
    print(f'{name}: {seeks} seeks, {decoded} AUs, {decoded * 512 * channels} samples exact')


def cold_start(tool, directory, packets, begin):
    # Cutting into the stream discards the preceding Core filter history.
    # The first AU still carries independent height signals. Remove their
    # Q15 contributions from the cold bed, then require master PCM after
    # the first 512-sample synthesis window.
    data = b''.join(packets[begin:])
    pcm, info = worker(tool, 'dts', data, 'decode')
    bed, _ = worker(tool, 'dts-bed', data, 'decode')
    units = len(packets) - begin
    order = (0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11)
    expected = dict(backend_profile='hd_ma_x', access_units=units, height_units=units,
                    fallback_units=0, speakers=[WAV_714[i] for i in order], frames=units * 512)
    if any(info.get(k) != v for k, v in expected.items()) or len(bed) != units * 512 * 8 * 4:
        raise AssertionError(f'cold start: unexpected presentation {info}')
    master = (directory / 'x_714_24.s32le').read_bytes()[begin * 512 * 12 * 4:]
    if len(master) != len(pcm) or len(pcm) != units * 512 * 12 * 4:
        raise AssertionError('cold start: unexpected PCM length')
    for i, row in enumerate(struct.iter_unpack('<12i', master)):
        output = [row[ch] >> 8 for ch in order]
        if i < 512:
            output[:8] = [v * 2**23 for v in struct.unpack_from('<8f', bed, i * 8 * 4)]
            for height, dest in enumerate((0, 1, 6, 7), 8):
                output[dest] -= (output[height] * 23170 + 16384) >> 15
        if struct.unpack_from('<12f', pcm, i * 12 * 4) != tuple(v / 2**23 for v in output):
            raise AssertionError(f'cold start: PCM mismatch at frame {i}')
    print(f'cold start: first AU unfold exact, {(units - 1) * 512 * 12} subsequent master samples exact')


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
    parser.add_argument('--library', type=Path, help='also test automatic heights via the C reader and Python')
    args = parser.parse_args()
    tool = args.tool.resolve()
    for layout, roles in [('51', WAV_51), ('71', WAV_71)]:
        for bits in (16, 24):
            compare(tool, args.directory, f'ma_{layout}_{bits}', roles)
    compare(tool, args.directory, 'ma_71_24_smooth', WAV_71, reference='ma_71_24')
    compare(tool, args.directory, 'ma_71_24_smooth', WAV_71, reference='ma_71_24', preroll=12)
    for name in ('x_714_24', 'x_714_24_smooth'):
        compare(tool, args.directory, name, WAV_714, reference='x_714_24')
        compare(tool, args.directory, name, WAV_71, reference='x_714_24_fold71', bed=True)
    if args.library:
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
        import ooa
        lib = ooa.Library(args.library)
        for name, channels in (('ma_71_24', 8), ('x_714_24', 12)):
            seek_master(tool, lib, args.directory, name, channels)
    for exponent in range(1, 9):
        compare(tool, args.directory, f'x_segments_{1 << exponent}', WAV_714,
                reference='x_heights', units=8)

    # AU 12 activates all speakers and depends on the prior Core history.
    x, _ = indexed_units(tool, args.directory / 'x_714_24.dts')
    ma, _ = indexed_units(tool, args.directory / 'ma_71_24.dts')
    cold_start(tool, args.directory, x, 12)
    reject(tool, 'missing-heights', x[:12] + [ma[12]] + x[13:])
