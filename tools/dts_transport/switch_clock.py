#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise a continuous DTS-UHD carrier across independent sender configurations."""
import argparse
from array import array
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from hashlib import sha256
from io import BytesIO
from itertools import pairwise
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from mbcontrol_clock import pack, tables
from receiver_clock import build, cases, listen, mp4, packets, pcm_track, receive, timestamps
from transport_receiver import build as build_omniphony


def observe(parser, receiver, wire, lanes, rate, periods, totals):
    """Two continuous third-party reads. Neither receives the switch locations."""
    raw = BytesIO(subprocess.check_output([parser, '--wire-payload'], input=wire))
    marks, data = listen(receiver, wire, lanes, rate)
    changes = []
    shortest = None
    extra = 0
    while header := raw.read(12):
        at, size = struct.unpack('<QI', header)
        pos, n = struct.unpack('<QH', data.read(10))
        if (at, size) != (pos, n):
            raise AssertionError(f'parsers disagree on Pa or Pd at {at}')
        # The sniffer returns whole words, Omniphony only Pd bytes in wire order.
        words = array('H', data.read(n + n % 2))
        words.byteswap()
        payload = words.tobytes()
        if raw.read(size) != payload[:size]:
            raise AssertionError(f'parsers disagree on payload at {at}')
        totals.update(bursts=1, odd_payloads=n % 2, omitted_nonzero=int(n % 2 and payload[n] != 0))
        period = periods[wire[at + 5] & 7] * 2 // lanes
        if not changes or changes[-1][1] != period:
            changes.append((at, period))
        # Each section has multiple bursts before any intentional pause.
        shortest = min(shortest, period) if shortest else period
        extra += period - shortest
    if data.read() or not changes or changes[0][0]:
        raise AssertionError('incomplete receiver coverage')
    changes.append((len(wire), None))
    totals.update(transitions=len(changes) - 2)
    return changes, marks, extra


def verify_switch(parser, receiver, wire, lanes, rate, mapping, expected, periods, controls, counts,
                  inserted, totals):
    changes, marks, extra = observe(parser, receiver, wire, lanes, rate, periods, totals)
    width = 2 * lanes
    gap_at, gap_frames = inserted
    if marks[-1] != ('End', len(wire) // width, gap_frames + extra):
        raise AssertionError(f'unexpected continuous receiver hold: {marks[-1]}')
    totals.update(continuous_extra_frames=marks[-1][2] - gap_frames)
    totals.update('continuous_' + kind.lower() for kind, _, _ in marks[:-1])
    # Restart only at Pa positions selected by the independent scanner and Pc.
    # Keep the original carrier and programme time bases across all restarts.
    stream, times = bytearray(), {}
    held = 0
    group = len(expected) // len(counts)
    sections = zip(pairwise(changes), counts, expected[::group], strict=True)
    for ((begin, period), (end, _)), count, first_packet in sections:
        if controls[wire[begin + 9]] != (count, 0, 2):
            raise AssertionError(f'switch outside the expected AU boundary at {begin}')
        events = []
        if gap_frames and begin <= gap_at < end:
            first = (gap_at - begin) // width
            header = (8 + width - 1) // width
            events = [('Late', first + 1, 1), ('Data', first + gap_frames + header, gap_frames)]
        es, starts = receive(receiver, wire[begin:end], lanes, rate, period, mapping, events, totals)
        origin = Fraction(begin // width - held, rate)
        if origin != first_packet[0]:
            raise AssertionError(f'Pc changed at {origin}, expected {first_packet[0]}')
        times.update((len(stream) + offset, origin + t) for offset, t in starts.items())
        stream.extend(es)
        held += (end - begin) // width - int(starts[len(es)] * rate)
    offset = 0
    for pts, duration, size, _, digest in expected:
        actual = 'SHA256:' + sha256(stream[offset:offset + size]).hexdigest()
        if (times[offset], times[offset + size], actual) != (pts, pts + duration, digest):
            raise AssertionError(f'packet or clock differs after receiver restart at {pts}')
        offset += size
    if offset != len(stream) or held != gap_frames:
        raise AssertionError('unexpected programme length or pause')
    totals.update(runs=1, aus=len(expected), held_frames=held)


def verify(args, root):
    periods, controls = tables(args.pdf)
    args.iec = args.refs / 'iec.rs'
    receiver, parser = build(args, root), build_omniphony(args.refs, root)
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    sources = {name: (track, clock) for name, track, clock, _ in cases(root)}
    for name, repeats, channels in [('ace', 1, (2, 8)), ('44100', 8, (2, 8)), ('192000-pbr', 4, (8,))]:
        # Four sync-aligned parts of the same programme. Preserve complete
        # prefetch groups and use a single MP4 as the independent clock.
        track, clock = sources[name]
        audio = replace(track, samples=track.samples * repeats)
        group = len(audio.samples) // 4
        source = root / 'source.mp4'
        source.write_bytes(mp4(pcm_track(), audio, fragmented=True, fragment_size=group)[0])
        expected = timestamps(*packets(args.ffprobe, source))
        rate = clock * 4
        for lanes in channels:
            for mapping in ('raw', 'fefe'):
                for counts in ((1, 2, 4, 8), (8, 1, 4, 2)):
                    parts = []
                    for i, count in enumerate(counts):
                        part = replace(audio, samples=audio.samples[group * i:group * (i + 1)])
                        source.write_bytes(mp4(pcm_track(), part)[0])
                        parts.append(pack(args.tool, source, name, mapping, rate, lanes, count, 2))
                    wire = b''.join(parts)
                    cut = int(expected[group + 2][0] * rate) * lanes * 2
                    totals = stats.setdefault('-'.join(map(str, counts)), Counter())
                    for frames in (0, 37):
                        test = wire[:cut] + bytes(frames * lanes * 2) + wire[cut:]
                        verify_switch(parser, receiver, test, lanes, rate, mapping, expected, periods,
                                      controls, counts, (cut, frames), totals)
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture')
    parser.add_argument('--refs', type=Path, required=True, help='pinned receiver sources and log crate')
    parser.add_argument('--pdf', type=Path, required=True, help='IEC 61937-5:2006/AMD1:2019 preview')
    parser.add_argument('--ffprobe', default='ffprobe')
    with tempfile.TemporaryDirectory() as work:
        verify(parser.parse_args(), Path(work))
