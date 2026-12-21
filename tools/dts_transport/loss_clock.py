#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Distinguish a late Type IV burst from a lost fragment on a fixed carrier."""
import argparse
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import tempfile

from mbcontrol_clock import pack, tables
from receiver_clock import SYNC, build, movie, mp4, packets, pcm_track, signals, timed_bursts, timestamps
from transport_pbr_receiver import pbr_frames, render
from transport_receiver import transmit


def gap_events(at, gap, period, width):
    # Late is measured at the first missing frame. Overdue and the end of
    # the returning preamble may occupy the same frame in the receiver.
    resume = at + gap + (8 + width - 1) // width
    overdue = at + period + 1
    events = [('Late', at + 1, 1)]
    if overdue <= resume:
        events.append(('Overdue', overdue, min(gap, period + 1)))
    if resume != overdue:
        events.append(('Data', resume, gap))
    return events


def disruptions(wire, count, period, width):
    span = period * width
    # Delay the middle burst of AU 2, preserving all compressed bytes.
    at = (2 * count + count // 2) * span
    for gap in (period - 1, period, period + 1):
        shifted = wire[:at] + bytes(gap * width) + wire[at:]
        yield 'pauses', shifted, gap_events(at // width, gap, period, width)

    # Replace or flag one burst instead, keeping the original duration.
    for index in sorted({0, count // 2, count - 1}):
        at = (2 * count + index) * span
        flagged = bytearray(wire)
        flagged[at + 4] |= 0x80
        yield 'flagged', flagged, []
        erased = wire[:at] + bytes(span) + wire[at + span:]
        yield 'erased', erased, gap_events(at // width, period, period, width)


def complete_units(records, wire, width, mapping, periods, controls):
    """Group actual sniffer records without the injected position or MP4 boundaries."""
    parts, start = [], None
    previous_hold = pause_bytes = 0
    for at, held, body in records:
        pc = int.from_bytes(wire[at + 4:at + 6], 'little')
        if pc & 0x80:  # IEC 61937-1 Table 5. The entire payload may be invalid.
            parts.clear()
            continue
        period = periods[(pc >> 8) & 7] * 4
        if mapping == 'lbr':
            # No BurstIndex. Interpret the gap as a pause and check the
            # alternative original timeline independently below.
            size = int.from_bytes(body[10:12], 'big')
            yield at - held * width, period, body[12:12 + size]
            continue
        count, index, _ = controls[body[0]]
        # One missing burst changes the expected index for N > 1. Only
        # remove the receiver's hold if the sequence continued in order.
        if index == len(parts):
            pause_bytes += (held - previous_hold) * width
        previous_hold = held
        at -= pause_bytes
        if index == 0:
            parts.clear()
            start = at
        if index != len(parts) or at != start + index * period:
            parts.clear()
            continue
        parts.append(body[1:] if mapping == 'raw' else body[12:])
        if len(parts) == count:
            yield start, period * count, b''.join(parts)
            parts.clear()


def check_packets(units, expected, bps):
    for (at, span, data), (pts, duration, size, _, digest) in zip(units, expected, strict=True):
        actual = (Fraction(at, bps), Fraction(span, bps), len(data), 'SHA256:' + sha256(data).hexdigest())
        if actual != (pts, duration, size, digest):
            raise AssertionError(f'unexpected AU or timestamp at {at}')


def cold_start(cli, root, units, rate, totals):
    # A gap in physical AU time invalidates the prefetch state. Start a new
    # decoder at the next sync, using its first XLL marker for the delay.
    after = next(i + 1 for i, (at, length, _) in enumerate(units[:-1]) if units[i + 1][0] != at + length)
    sync = next(i for i in range(after, len(units)) if units[i][2].startswith(SYNC))
    start = units[sync][0]
    first = start // units[sync][1]
    frames = list(pbr_frames(b''.join(data for _, _, data in units[sync:])))
    audible = next(i + frame[4] for i, frame in enumerate(frames, first) if frame[4] is not None)
    render(cli, root, [(at, data) for at, data, *_ in frames], rate, first, audible, totals)
    totals.update(restarts=1, skipped_predictive=sync - after)


def shorter_lbr(args, root, name, audio, clock, erased, span):
    # Repack a shorter programme independently and insert a pause.
    at = 2 * span
    short = replace(audio, samples=audio.samples[:2] + audio.samples[3:])
    other, _ = transmit(args.tool, root, name + '-short', short, clock, 2)
    if erased != other[:at] + bytes(span) + other[at:]:
        raise AssertionError('different carriers for the LBR ambiguity case')
    path = root / 'short.mp4'
    path.write_bytes(movie(pcm_track(), short)[0])
    return timestamps(*packets(args.ffprobe, path))


def verify(args, root):
    spec = tables(args.pdf)
    receiver = build(args, root)
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for name, audio, clock, modes in signals(root):
        lbr = audio.fourcc == b'dtse'
        source = root / 'source.mp4'
        source.write_bytes((movie if lbr else mp4)(pcm_track(), audio, fragmented=True, fragment_size=2)[0])
        expected = timestamps(*packets(args.ffprobe, source))
        if lbr:
            source = root / 'source.es'
            source.write_bytes(b''.join(audio.samples))
        rate = clock * 4
        for lanes, count, delay in modes:
            width = 2 * lanes
            period = int(expected[0][1] * rate / count)
            for mapping in (('lbr',) if lbr else ('raw', 'fefe')):
                totals = stats.setdefault(f'{audio.fourcc.decode()}-{lanes}ch', Counter())
                wire = pack(args.tool, source, name, mapping, rate, lanes, count, delay)
                totals.update(configs=1)
                for action, modified, events in disruptions(wire, count, period, width):
                    totals[action] += 1
                    records = timed_bursts(receiver, modified, lanes, rate, events, totals)
                    if lbr and action == 'erased':
                        short_clock = shorter_lbr(args, root, name, audio, clock, modified, period * width)
                        records = list(records)
                        paused = complete_units(records, modified, width, mapping, *spec)
                        check_packets(paused, short_clock, width * rate)
                        # With external knowledge of a missing AU, use the
                        # unadjusted Pa positions for the original clock.
                        records = ((pos, 0, body) for pos, _, body in records)
                        totals.update(ambiguous_lbr=1)
                    units = list(complete_units(records, modified, width, mapping, *spec))
                    if action == 'pauses':
                        check_packets(units, expected, width * rate)
                        totals.update(paused_aus=len(units), merged_marks=int(events[-1][0] == 'Overdue'))
                        continue
                    check_packets(units, expected[:2] + expected[3:], width * rate)
                    totals.update(intact_aus=len(units))
                    if args.cli and name.endswith('-pbr'):
                        cold_start(args.cli, root, units, audio.rate, totals)
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture')
    parser.add_argument('--iec', type=Path, required=True, help='bitstream-decoders iec.rs')
    parser.add_argument('--pdf', type=Path, required=True, help='IEC 61937-5:2006/AMD1:2019 preview')
    parser.add_argument('--ffprobe', default='ffprobe')
    parser.add_argument('--cli', type=Path, help='ooa with DTS-UHD XLL rendering for cold restart checks')
    with tempfile.TemporaryDirectory() as work:
        verify(parser.parse_args(), Path(work))
