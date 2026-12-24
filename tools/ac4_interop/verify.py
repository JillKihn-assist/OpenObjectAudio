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
from ac4_group_timing import properties  # noqa: E402
from fixtures.ac4_adaptive import packet, timing  # noqa: E402
from fixtures.ac4_hfr import RATES, fragment  # noqa: E402
from ooa import Library  # noqa: E402

PCM_SCALE = 32768  # ICL Forge reports full-scale units, OOA keeps IMDCT units.
RELATIVE_LIMIT = 4e-7


def reference(executable, mode, data, fraction=1):
    args = [executable, mode]
    if fraction > 1:
        args.append(str(fraction))
    result = subprocess.run(args, input=data, capture_output=True)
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


def measure_metadata_lag(expected, updates):
    # Complete timelines are ordered by absolute sample and signal. Matching
    # by frame would lose updates carried across one or more AU boundaries.
    if not expected or len(updates) != len(expected):
        raise AssertionError(f'Complete updates {len(updates)}/{len(expected)}')
    delays = set()
    for a, b in zip(updates, expected):
        end = 7 if b[2] else 10  # LFE carries no position.
        if a[1:5] != b[1:5] or not np.allclose(a[5:end], b[5:end], atol=1e-12, rtol=0):
            raise AssertionError(f'OAMD ICL {a}, OOA {b}')
        delays.add(a[0] - b[0])
    if len(delays) != 1:
        raise AssertionError(f'Inconsistent OAMD lags: {sorted(delays)}')
    return delays.pop()


def measure_pcm_lag(ooa, icl, frame, tolerance):
    # Hold out both edge AUs. The search includes the neighbouring
    # whole-frame shifts and uses no decoder latency or metadata.
    probe = ooa[frame:-frame]
    i, ch = np.unravel_index(np.abs(probe).argmax(), probe.shape)
    # A candidate must match even the strongest sample. Check all
    # surviving offsets across every signal, including quiet objects.
    places = icl[i:i + len(icl) - len(probe) + 1, ch]
    candidates = np.flatnonzero(np.abs(places * PCM_SCALE - probe[i, ch]) < tolerance[ch])
    lag = None
    for pos in candidates:
        if np.all(np.abs(icl[pos:pos + len(probe)] * PCM_SCALE - probe) < tolerance):
            if lag is not None:
                raise AssertionError(f'Ambiguous PCM lags: {lag}, {pos - frame}')
            lag = int(pos) - frame
    if lag is None:
        raise AssertionError('No common PCM lag across signals')
    return lag


def compare_pcm(blocks, reference_pcm, metadata_lag):
    # Index 13 only. Both rates have F=2048 and no sample rate conversion.
    frame = blocks[0].frames
    pcm = np.concatenate([np.frombuffer(b.pcm, np.float32) for b in blocks])
    x = pcm.reshape(-1, blocks[0].channels).astype(float)
    icl = reference_pcm.reshape(-1, blocks[0].channels, frame)
    icl = icl.transpose(0, 2, 1).reshape(-1, blocks[0].channels).astype(float)
    # The synthesis window spans 640 points. OOA removes 289 from the first
    # controlled slot. Count that boundary separately through the next 32-point grid.
    start = 352
    peak = np.abs(x[start:]).max(axis=0)
    lag = measure_pcm_lag(x, icl, frame, peak * RELATIVE_LIMIT)
    # Check the pinned implementation only after measuring both clocks.
    if metadata_lag != 1313 or lag - metadata_lag != frame // 2:
        raise AssertionError(f'Index 13 lags: PCM {lag}, OAMD {metadata_lag}')
    y = icl[lag:lag + len(x)]
    residual = np.abs(x - y * PCM_SCALE)
    relative = residual[start:].max(axis=0) / peak
    if not np.all((peak > 0) & (relative < RELATIVE_LIMIT)) or not np.isfinite(residual).all():
        raise AssertionError(f'PCM peak-relative errors per signal: {relative}')
    # Measure the scale over the shared interior, without fitting individual tracks.
    gain = (x[start:] * y[start:]).sum() / (y[start:]**2).sum()
    same_clock = x[start:] - icl[metadata_lag + start:metadata_lag + len(x)] * PCM_SCALE
    return dict(pcm_lag=lag, pcm_minus_metadata_lag=lag - metadata_lag,
                measured_scale=float(gain), compared=x[start:].size,
                max_abs=float(residual[start:].max()), max_relative=float(relative.max()),
                startup_values=x[:start].size, startup_max=float(residual[:start].max()),
                tail_values=x[-lag:].size, tail_max=float(residual[-lag:].max()),
                metadata_lag_only_max=float(np.abs(same_clock).max()))


def compare(library, executable, mode, m, lfe, triple, index, rate, transmission=None):
    transport, fraction = transmission or (index, 1)

    def encode(units, start):
        if not transmission:
            return b''.join(units)
        return b''.join(part for i, unit in enumerate(units, start)
                        for part in fragment(unit, transport, fraction, i*fraction))

    packets = [packet(m, lfe, i, index=index, rate=rate, triple=triple) for i in range(8)]
    core = mode == 'core'
    options = dict(ajoc='adaptive_core', qin_order=m > 3) if core else dict(ajoc='adaptive')
    data = encode(packets, 0)
    with library.ac4_reader(**options, hfr=bool(transmission)) as reader:
        blocks = list(reader.decode([data]))
    frames, updates, pcm = reference(executable, mode, data, fraction)
    if transmission:
        # Compare the external decoder to its own ordinary frames, so the
        # two implementations' distinct resampling filters stay separate.
        base, ordinary, samples = reference(executable, mode, b''.join(packets))
        if base != frames or ordinary != updates or not np.array_equal(samples, pcm):
            raise AssertionError('External HFR output differs from the same complete codec frames')
        with library.ac4_reader(**options) as reader:
            plain = list(reader.decode(packets))
        if (len(plain) != len(blocks) or any(b.pcm != p.pcm or b.object_updates != p.object_updates
                                             for b, p in zip(blocks, plain))):
            raise AssertionError('OOA HFR output differs from the same complete codec frames')
        if not np.isfinite(pcm).all() or not np.any(pcm) or not any(any(b.pcm) for b in blocks):
            raise AssertionError('Invalid or silent HFR output')
    width = m + lfe + int(not core)
    if len(blocks) != len(packets) or len(frames) != len(packets):
        raise AssertionError('Decoded AU count')
    latency = frames[0][3]
    start = 0
    expected = []
    for i, (frame, b) in enumerate(zip(frames, blocks)):
        if (frame != (i, rate, b.frames, latency, width) or b.start_sample != start or
                (b.sequence_counter, b.sample_rate, b.object_count, b.lfe_first) != (i*fraction, rate, width, lfe) or
                (b.access_unit, b.rate_fraction, b.frame_rate_index, b.audio_frame_rate_index) !=
                (i*fraction, fraction, transport, index)):
            raise AssertionError(f'Frame {i}: ICL {frame}, OOA start {b.start_sample}, length {b.frames}')
        if len(b.object_updates) != width:
            raise AssertionError(f'Frame {i}: expected one update per signal')
        for u in b.object_updates:
            expected.append((start + u.sample_offset, u.signal_index, lfe and u.signal_index == 0,
                             u.ramp_samples, u.active, u.gain, u.priority, u.x, u.y, u.z))
        start += b.frames
    if pcm.size != start * width:
        raise AssertionError(f'PCM {pcm.size}/{start * width}')
    visible = len(updates)
    # Feed complete, silent AUs to drain delayed metadata and the QMF tail.
    # Verify that the original window stays unchanged on the second pass.
    continuation = b''
    if index == 13 or visible < len(expected):
        extra = 2 if index == 13 else 6
        continuation = encode((packet(m, lfe, i, index=index, rate=rate, triple=triple, silence='all',
                                      dmx=timing(0), umx=timing(0)) for i in range(8, 8+extra)), 8)
        extended, later, longer_pcm = reference(executable, mode, data + continuation, fraction)
        if (extended[:len(frames)] != frames or later[:len(updates)] != updates
                or not np.array_equal(pcm, longer_pcm[:pcm.size])):
            raise AssertionError('Continuation changed earlier output')
        updates = later
        pcm = longer_pcm
    metadata_lag = measure_metadata_lag(expected, updates)
    if metadata_lag != latency or visible != sum(u[0] < start for u in updates):
        raise AssertionError(f'OAMD lag {metadata_lag}, reported {latency}, visible updates {visible}')
    row = dict(mode=mode, m=m, lfe=lfe, triple=triple, index=index, rate=rate,
               input_sha256=sha256(data).hexdigest(), frames=[b.frames for b in blocks],
               reported_latency=latency, metadata_lag=metadata_lag,
               matched_updates=len(expected), after_window=len(expected) - visible,
               continuation_sha256=sha256(continuation).hexdigest() if continuation else None)
    if transmission:
        row.update(transmission_index=transport, rate_fraction=fraction, reference_values=start*width)
    if index == 13:
        row.update(compare_pcm(blocks, pcm, metadata_lag))
    return row


def splice_clocks(library, executable):
    # Fractional transmission rates in Table 47. Compare a complete frame
    # on each side of the cut, so relocking and a persistent shift differ.
    rows = []
    for index, fraction in ((8, 2), (11, 2), (11, 4)):
        samples = (800, 801, 801, 801, 801) if index == 8 else (400, 400, 401, 400, 401)
        unit = packet(5, True, 0, index=RATES[index, fraction], triple=True, wet=True)
        # Full has six dynamic signals and LFE. In the splice frame,
        # schedule a second update inside fragment two on every phase.
        factor = 28 if index == 8 else 15
        splice = packet(5, True, 0, index=RATES[index, fraction], triple=True, wet=True,
                        umx=timing(21, (1, 2), (factor, 1)) + properties(range(56, 62), True, twice=True))
        offsets = ((53,), (53, 21 + 32 * factor), (53,))
        quiet = packet(5, True, 0, index=RATES[index, fraction], triple=True, wet=True, silence='all',
                       dmx=timing(0), umx=timing(0))
        for prior in range(0, 5 * fraction, fraction):
            for resume in range(1, 5 * fraction, fraction):
                follow = resume + fraction - 1
                counters = [*range(prior, prior + fraction), 0, *range(resume, follow + fraction)]
                parts = (fragment(unit, index, fraction, prior)
                         + fragment(splice, index, fraction, 0, next_seq=resume)
                         + fragment(unit, index, fraction, follow))
                with library.ac4_reader(ajoc='adaptive', hfr=True) as reader:
                    blocks = list(reader.decode(parts))
                actual = [b.frames for b in blocks]
                data = b''.join(parts)
                frames, visible, _ = reference(executable, 'full', data, fraction)
                lengths = [f[2] for f in frames]
                # Zero inherits the next phase. OOA follows the transmitted
                # counters from the second fragment. The pinned reference
                # assigns the inherited phase to the entire coded frame.
                phase = prior + fraction
                clock = counters.copy()
                clock[fraction] = phase
                expected = [sum(samples[c % 5] for c in clock[i:i+fraction])
                            for i in range(0, len(clock), fraction)]
                whole = sum(samples[c % 5] for c in range(phase, phase + fraction))
                if actual != expected or lengths != [expected[0], whole, expected[2]]:
                    raise AssertionError(f'Splice {index} {counters}: ICL {lengths}, OOA {actual}, '
                                         f'transmission {expected}, whole frame {whole}')
                # Silent units drain the reference's delayed updates. Both
                # libraries place each update at the same offset in its frame,
                # so only the frames after the splice move by the length gap.
                drain = b''.join(part for k in range(1, 5)
                                 for part in fragment(quiet, index, fraction, follow + k * fraction))
                longer, later, _ = reference(executable, 'full', data + drain, fraction)
                if longer[:len(frames)] != frames or later[:len(visible)] != visible:
                    raise AssertionError(f'Splice {index} {counters}: continuation changed earlier output')
                ours = []
                for i, b in enumerate(blocks):
                    updates = [(u.sample_offset, u.signal_index) for u in b.object_updates]
                    if (b.start_sample != sum(actual[:i]) or b.object_count != 7 or
                            updates != [(t, c) for t in offsets[i] for c in range(7)]):
                        raise AssertionError(f'Splice {index} {counters}: unexpected OOA updates in frame {i}')
                    ours.extend((b.start_sample + t, c) for t, c in updates)
                if len(later) != len(ours):
                    raise AssertionError(f'Splice {index} {counters}: ICL updates {len(later)}/{len(ours)}')
                gap = actual[1] - lengths[1]
                lags = [(t - o, c) for (t, c, *_), (o, _) in zip(later, ours)]
                wanted = [(frames[0][3] - gap * (o >= sum(actual[:2])), c) for o, c in ours]
                if lags != wanted:
                    raise AssertionError(f'Splice {index} {counters}: update lags {sorted(set(lags))}')
                # Both readings use the inherited phase for the first fragment.
                # They part at the second one unless it resumes on the next phase.
                relock = actual[0] + samples[phase % 5] if (resume - phase) % 5 != 1 else None
                rows.append(dict(index=index, fraction=fraction, counters=counters,
                                 sha256=sha256(data).hexdigest(), ooa=actual, icl=lengths,
                                 match=actual == lengths, relock_sample=relock,
                                 continuation_sha256=sha256(drain).hexdigest(),
                                 updates=len(ours), metadata_lags=sorted({lag for lag, _ in lags})))
    return rows


def cases(hfr=False):
    for rate in (48000, 44100):
        for m in range(1, 17):
            for lfe in (False, True):
                yield m, lfe, False, 13, rate
                if m >= 3 and m % 2:
                    yield m, lfe, True, 13, rate
    for index in range(13):
        for m in (1, 5, 16):
            yield m, True, m == 5, index, 48000
    if hfr:
        for transmission, index in RATES.items():
            for m in (1, 5, 16):
                yield m, True, m == 5, index, 48000, transmission


def summary(rows):
    tested = [r for r in rows if 'compared' in r]
    gains = [r['measured_scale'] for r in tested]
    return dict(cases=len(rows), audio_frames=sum(len(r['frames']) for r in rows),
                access_units=sum(len(r['frames'])*r.get('rate_fraction', 1) for r in rows),
                hfr_cases=sum('rate_fraction' in r for r in rows),
                hfr_updates=sum(r['matched_updates'] for r in rows if 'rate_fraction' in r),
                hfr_reference_values=sum(r.get('reference_values', 0) for r in rows),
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
    parser.add_argument('--hfr', action='store_true', help='Also compare split frames (libooa ABI 1.84+)')
    args = parser.parse_args()
    library = Library(args.libooa.resolve())
    report = dict(libooa_sha256=sha256(args.libooa.read_bytes()).hexdigest(),
                  adapter_sha256=sha256(args.icl.read_bytes()).hexdigest(),
                  abi=library.abi, numpy=np.__version__, summary={}, rows=[])
    for mode in ('core', 'full'):
        rows = []
        for case in cases(args.hfr):
            try:
                rows.append(compare(library, args.icl.resolve(), mode, *case))
            except Exception as error:
                raise RuntimeError(f'{mode} (m, lfe, triple, index, rate[, transport]) = {case}') from error
        report['summary'][mode] = summary(rows)
        report['rows'].extend(rows)
    if args.hfr:
        report['splice_clocks'] = splice_clocks(library, args.icl.resolve())
        report['summary']['splice_clock_differences'] = sum(not r['match'] for r in report['splice_clocks'])
        report['summary']['splice_relocks'] = sum(r['relock_sample'] is not None for r in report['splice_clocks'])
    args.output.write_text(json.dumps(report, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    print(json.dumps(report['summary'], indent=2))


if __name__ == '__main__':
    main()
