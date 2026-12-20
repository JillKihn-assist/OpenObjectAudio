# SPDX-License-Identifier: Apache-2.0
"""Receive complete Type IV profile 0 carriers offline. See docs/TRANSPORT_API.md."""
import argparse
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from hashlib import sha256
from io import BytesIO
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_dts_transport import cases


# Omniphony spdif 0.1.1 and harletty-bridge 0.9.0 (GPL-3.0-or-later),
# plus Omniphony's locked log 0.4.34 (MIT OR Apache-2.0).
PINS = {
    'parser.rs': '76b86cef6cde9dbdc789c9606c00c7fe924a90dc894c841a56508302c6286d9d',
    'burst.rs': '3243cda260507b0514aa6655e3413b434d621822d7364f773e93830db153f1f8',
    'dts_spdif.rs': 'bb76cdd8479661823225e04ba48de007122cc27441bbde3377a917e15a17110e',
    'log.crate': 'f9f8bd3e56ce4dfc153cf470fffbfa98c7620958b312ca5c3a4b8d5181fd13c6',
}


def build(refs, root):
    for name, expected in PINS.items():
        data = (refs / name).read_bytes()
        if sha256(data).hexdigest() != expected:
            raise ValueError(f'{name}: expected SHA-256 {expected}')
        (root / name).write_bytes(data)
    (root / 'receiver.rs').write_bytes(Path(__file__).with_suffix('.rs').read_bytes())
    subprocess.run(['tar', '-xzf', 'log.crate'], check=True, cwd=root)
    subprocess.run(['rustc', '--edition=2021', '--crate-type=rlib', '--crate-name=log',
                    'log-0.4.34/src/lib.rs'], check=True, cwd=root)
    subprocess.run(['rustc', '--edition=2024', '--extern', 'log=liblog.rlib', 'receiver.rs'],
                   check=True, cwd=root)
    return root / 'receiver'


def decode(ffmpeg, data, track, times):
    # Framehash lists one decoded PCM frame per AU in sample time.
    report = subprocess.check_output([
        ffmpeg, '-nostdin', '-xerror', '-v', 'error', '-f', 'dts', '-i', 'pipe:0',
        '-c:a', 'pcm_f32le', '-f', 'framehash', 'pipe:1'], input=data)
    lines = report.decode().splitlines()
    base, = [Fraction(row.partition(':')[2].strip()) for row in lines if row.startswith('#tb ')]
    rows = [line.split(',') for line in lines if not line.startswith('#')]
    if base != Fraction(1, track.rate) or len(rows) != len(track.samples):
        raise AssertionError(report)
    frames = 0
    for (_, _, pts, count, length, digest), start, end in zip(rows, times, times[1:]):
        if int(pts) * base != start or int(count) * base != end - start:
            raise AssertionError(f'PCM interval at {pts} differs from carrier [{start}, {end})')
        if int(length) != int(count) * track.waveforms * 4 or digest.strip() == sha256(bytes(int(length))).hexdigest():
            raise AssertionError(f'empty or incomplete PCM at {pts}')
        frames += int(count)
    return frames


def verify(args, root):
    receiver = build(args.refs, root)
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for name, track, _, modes in cases(root):
        if track.fourcc not in (b'dtsl', b'dtse'):
            continue
        variants = [(name, track, name in ('xll-stereo', 'xll-96'))]
        # FFmpeg 9.1 needs a sync word on every LBR frame and does not
        # handle the 3/2 duration modifier. Keep the original vectors too.
        if track.fourcc == b'dtse' and not (track.udts[19] & 0x40):  # ddts.LBRDurationMod
            synced = (track.samples[0],) + (track.samples[1],) * (len(track.samples) - 1)
            variants.append((name + '-sync', replace(track, samples=synced), True))
        for label, source, pcm in variants:
            src = root / f'{label}.es'
            src.write_bytes(b''.join(source.samples))
            for lanes, _, _ in modes:
                dst = root / f'{label}-{lanes}.iec'
                fmt = 'dts-hd' if lanes == 8 else 'dts-hd-2ch'
                info = json.loads(subprocess.check_output([args.tool, 'pack', fmt, src, dst,
                                                           '--chunk-frames', '257']))
                wire = dst.read_bytes()
                result = BytesIO(subprocess.check_output([receiver], input=wire))
                byte_rate = 2 * lanes * info['carrier_rate_hz']
                times, restored = [], bytearray()
                for i, original in enumerate(source.samples):
                    start, length = struct.unpack('<QI', result.read(12))
                    au = result.read(length)
                    if au != original or length != len(original):
                        raise AssertionError(f'{dst.name}: receiver payload differs at AU {i}')
                    times.append(Fraction(start, byte_rate))
                    restored.extend(au)
                times.append(Fraction(len(wire), byte_rate))
                if result.read() or times != [Fraction(i * source.ticks, source.clock) for i in range(len(times))]:
                    raise AssertionError(f'{dst.name}: receiver clock or packet count differs')
                totals = stats.setdefault(source.fourcc.decode(), Counter())
                totals.update(configs=1, aus=len(source.samples), carrier_bytes=len(wire), au_bytes=len(restored))
                if pcm:
                    frames = decode(args.ffmpeg, restored, source, times)
                    totals.update(pcm_aus=len(source.samples), pcm_frames=frames)
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--refs', type=Path, required=True, help='directory containing the four pinned inputs')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    print(subprocess.check_output([args.ffmpeg, '-version'], text=True).splitlines()[0])
    with tempfile.TemporaryDirectory() as directory:
        verify(args, Path(directory))
