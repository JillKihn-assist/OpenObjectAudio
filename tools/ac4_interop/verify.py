#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline adaptive A-JOC comparison against an independently linked ICL Forge decoder."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import sys

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / 'tests'), str(ROOT / 'python')]
from fixtures.ac4_adaptive import packet, timing  # noqa: E402
from ooa import Library  # noqa: E402


def reference(executable, mode, data):
    result = subprocess.run([executable, mode], input=data, capture_output=True)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors='replace'))
    frames, updates = [], []
    for line in result.stderr.decode().splitlines():
        kind, *fields = line.split()
        if kind == 'F':
            frames.append(tuple(map(int, fields)))
        elif kind == 'U':
            channel, lfe, t, ramp, active = map(int, fields[:5])
            db, priority, x, y, z = map(float, fields[5:])
            updates.append((t, channel, lfe, ramp, active, 10**(db/20), priority, x, y, z))
        else:
            raise ValueError(line)
    # A delayed frame may contain several updates per signal. libooa emits time-major records.
    return frames, sorted(updates), np.frombuffer(result.stdout, np.float32)


def compare_pcm(blocks, reference_pcm, latency):
    # Index 13 only. Both rates have F=2048 and no sample rate conversion.
    ooa = np.concatenate([np.frombuffer(b.pcm, np.float32) for b in blocks])
    ooa = ooa.reshape(-1, blocks[0].channels).astype(float)
    icl = reference_pcm.reshape(-1, blocks[0].channels, 2048)
    icl = icl.transpose(0, 2, 1).reshape(-1, blocks[0].channels).astype(float)
    lag = latency + 1024
    # The synthesis window spans 640 points. OOA removes 289 from the first
    # controlled slot. Count that boundary separately through the next 32-point grid.
    start = 352
    x, y = ooa, icl[lag:lag+len(ooa)]
    residual = np.abs(x - y * 32768)
    peak = np.abs(x[start:]).max(axis=0)
    relative = residual[start:].max(axis=0) / peak
    if not np.all((peak > 0) & (relative < 4e-7)) or not np.isfinite(residual).all():
        raise AssertionError(f'PCM peak-relative errors per signal: {relative}')
    # Measure the scale over the shared interior, without fitting individual tracks.
    gain = (x[start:] * y[start:]).sum() / (y[start:]**2).sum()
    same_clock = x[start:] - icl[latency+start:latency+len(ooa)] * 32768
    return dict(pcm_lag=lag, measured_scale=float(gain), compared=x[start:].size,
                max_abs=float(residual[start:].max()), max_relative=float(relative.max()),
                startup_values=x[:start].size, startup_max=float(residual[:start].max()),
                tail_values=x[-lag:].size, tail_max=float(residual[-lag:].max()),
                metadata_lag_only_max=float(np.abs(same_clock).max()))


def compare(library, executable, mode, m, lfe, triple, index, rate):
    packets = [packet(m, lfe, i, index=index, rate=rate, triple=triple) for i in range(8)]
    core = mode == 'core'
    options = dict(ajoc='adaptive_core', qin_order=m > 3) if core else dict(ajoc='adaptive')
    with library.ac4_reader(**options) as reader:
        blocks = list(reader.decode(packets))
    data = b''.join(packets)
    frames, updates, pcm = reference(executable, mode, data)
    width = m + lfe + int(not core)
    if len(blocks) != len(packets) or len(frames) != len(packets):
        raise AssertionError('Decoded AU count')
    latency = frames[0][3]
    start = 0
    expected = []
    for i, (frame, b) in enumerate(zip(frames, blocks)):
        if (frame != (i, rate, b.frames, latency, width) or b.start_sample != start or
                (b.sequence_counter, b.sample_rate, b.object_count, b.lfe_first) != (i, rate, width, lfe)):
            raise AssertionError(f'Frame {i}: ICL {frame}, OOA start {b.start_sample}, length {b.frames}')
        if len(b.object_updates) != width:
            raise AssertionError(f'Frame {i}: expected one update per signal')
        for u in b.object_updates:
            expected.append((start + u.sample_offset + latency, u.signal_index, lfe and u.signal_index == 0,
                             u.ramp_samples, u.active, u.gain, u.priority, u.x, u.y, u.z))
        start += b.frames
    # Account for reference-side latency, including delayed updates.
    visible = [u for u in expected if u[0] < start]
    if len(updates) != len(visible) or pcm.size != start * width:
        raise AssertionError(f'Visible updates {len(updates)}/{len(visible)}, PCM {pcm.size}/{start * width}')
    # Feed complete, silent AUs to drain delayed metadata and the QMF tail.
    # Verify that the original window stays unchanged on the second pass.
    continuation = b''
    if index == 13 or len(visible) < len(expected):
        extra = 2 if index == 13 else 6
        continuation = b''.join(packet(m, lfe, i, index=index, rate=rate, triple=triple, silence='all',
                                       dmx=timing(0), umx=timing(0)) for i in range(8, 8+extra))
        extended, later, longer_pcm = reference(executable, mode, data + continuation)
        if (extended[:len(frames)] != frames or later[:len(updates)] != updates
                or not np.array_equal(pcm, longer_pcm[:pcm.size])):
            raise AssertionError('Continuation changed earlier output')
        updates = later
        pcm = longer_pcm
    if len(updates) != len(expected):
        raise AssertionError(f'Complete updates {len(updates)}/{len(expected)}')
    for a, b in zip(updates, expected):
        end = 7 if b[2] else 10  # LFE carries no position.
        if a[:5] != b[:5] or not np.allclose(a[5:end], b[5:end], atol=1e-12, rtol=0):
            raise AssertionError(f'OAMD ICL {a}, OOA after delay {b}')
    row = dict(mode=mode, m=m, lfe=lfe, triple=triple, index=index, rate=rate,
               input_sha256=sha256(data).hexdigest(), frames=[b.frames for b in blocks],
               metadata_lag=latency, matched_updates=len(expected), after_window=len(expected)-len(visible),
               continuation_sha256=sha256(continuation).hexdigest() if continuation else None)
    if index == 13:
        row.update(compare_pcm(blocks, pcm, latency))
    return row


def cases():
    for rate in (48000, 44100):
        for m in range(1, 17):
            for lfe in (False, True):
                yield m, lfe, False, 13, rate
                if m >= 3 and m % 2:
                    yield m, lfe, True, 13, rate
    for index in range(13):
        for m in (1, 5, 16):
            yield m, True, m == 5, index, 48000


def summary(rows):
    tested = [r for r in rows if 'compared' in r]
    gains = [r['measured_scale'] for r in tested]
    return dict(cases=len(rows), access_units=sum(len(r['frames']) for r in rows),
                matched_updates=sum(r['matched_updates'] for r in rows),
                after_window=sum(r['after_window'] for r in rows),
                pcm_cases=len(tested), scale_range=[min(gains), max(gains)],
                compared=sum(r['compared'] for r in tested),
                startup_values=sum(r['startup_values'] for r in tested),
                tail_values=sum(r['tail_values'] for r in tested),
                **{k: max(r[k] for r in tested) for k in
                   ('max_abs', 'max_relative', 'startup_max', 'tail_max', 'metadata_lag_only_max')})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--libooa', type=Path, required=True)
    parser.add_argument('--icl', type=Path, required=True, help='ICL Forge adapter built from icl.cpp')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    library = Library(args.libooa.resolve())
    report = dict(libooa_sha256=sha256(args.libooa.read_bytes()).hexdigest(),
                  adapter_sha256=sha256(args.icl.read_bytes()).hexdigest(),
                  abi=library.abi, numpy=np.__version__, summary={}, rows=[])
    for mode in ('core', 'full'):
        rows = []
        for case in cases():
            try:
                rows.append(compare(library, args.icl.resolve(), mode, *case))
            except Exception as error:
                raise RuntimeError(f'{mode} (m, lfe, triple, index, rate) = {case}') from error
        report['summary'][mode] = summary(rows)
        report['rows'].extend(rows)
    args.output.write_text(json.dumps(report, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    print(json.dumps(report['summary'], indent=2))


if __name__ == '__main__':
    main()
