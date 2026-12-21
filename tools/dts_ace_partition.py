#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure mid/side endpoints after the first band in the AndroidX ACE stream.

Only the substream boundaries come from ooa_streams. All variants use
unary21 and per-bin-tail. The selected model-1 and model-4 sequences need
no masking estimate. Equal primary residuals do not imply equal waveforms.
"""
import argparse
from collections import Counter
from math import log2
from pathlib import Path

from dts_ace_budget import Bits, WIDTH, ace_tables, inspect, read_androidx, stream_headers
from dts_ace_mono import ShapeReader
from dts_ace_refinement import control, width
from extract_dts_ace import PIN


def partitions(reader, h, data, quotas, *, all_windows=False):
    if h.highres or not h.all_mid_side:
        raise ValueError('expected normal-resolution mid/side bands')
    # All active channels are coded. Track the first refinement and the
    # two guaranteed bits per uncoded band separately from the shape budget.
    bits = Bits(h.data, len(h.data) - len(data))
    sizes = [width(b, q) for b, q in enumerate(quotas)]
    bits.read(2 * (sum(sizes) + 21 - h.coded))
    balance = len(data) - sum(quotas) - 2 * (21 - h.coded)
    reorder = reader.centered and (all_windows or not h.short)
    for b, q in enumerate(quotas):
        n = WIDTH[b]
        log_q4 = round(16 * log2(n))
        distance = h.coded - b
        share = int(balance * 7 / 32) if distance > 4 else int(balance / distance)
        start = bits.position
        shape = q - 2 * sizes[b]
        budget = min(shape + share, len(h.data) - start)
        if budget > 0:
            # Table 9-89 charges the partition index against the first
            # component when computing any transfer to the second.
            mid, side, index, level = reader.split(bits, 2*n, log_q4 + 16, budget, b >= 21 - h.ms_mono)
            large, small = max(mid, side), min(mid, side)
            reader.vector(bits, n, log_q4, large, reorder=reorder)
            if index not in (0, level):
                small += max(0, large - (bits.position - start) - 3)
                reader.vector(bits, n, log_q4, small, reorder=reorder)
            yield b, start, index, level
        balance += shape - (bits.position - start)


def compare(streams, reader, first, last, *, all_windows=False, mixed=False):
    total = endpoints = aligned = different = long = 0
    failures = Counter()
    for headers in streams:
        for au, (data, quotas, equal) in enumerate(control(headers, first, last, tail=1), first):
            h = headers[au]
            if not equal and not mixed:
                raise ValueError(f'unexpected primary residuals at AU {au}')
            different += not equal
            long += not h.short
            codes = list(partitions(reader, h, data, quotas, all_windows=all_windows))
            total += len(codes)
            mismatch = [code for code in codes if code[2] != code[3]]
            endpoints += len(codes) - len(mismatch)
            if mismatch:
                failures[(au, *mismatch[0])] += 1
            else:
                aligned += 1
    print(f'AU {first}..{last}: mid-only {endpoints}/{total} indices, '
          f'all mid-only {aligned}/{len(streams)*(last-first+1)} streams, '
          f'{long} long windows, {different} unequal primary residual sequences')
    if reader.component and not reader.centered and not mixed:
        for (au, b, start, index, level), count in sorted(failures.items()):
            print(f'  {count} first mismatch at AU {au}, band {b}, bit {start}: {index}/{level}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams built with DTS-UHD ACE')
    parser.add_argument('--androidx', type=Path, required=True)
    parser.add_argument('--pdf', type=Path, required=True, help=PIN['standard'])
    args = parser.parse_args()
    data = read_androidx(args.androidx)
    rows = inspect(args.tool, data)
    table = ace_tables(args.pdf)
    streams = [stream_headers(rows, data, pair) for pair in range(1, 5)]
    # The final run applies the same index map in both windows as a control.
    for profile, both in (('joint', False), ('component', False), ('centered', False), ('centered', True)):
        print(profile + (' in both windows' if both else ''))
        reader = ShapeReader(table, component=profile == 'component', centered=profile == 'centered')
        for first, last in ((187, 233), (161, 162)):
            compare(streams, reader, first, last, all_windows=both)
        # Additional model-1 anchors: pairs 2/4 at AU 138, 1/3 at AU 185.
        # Retain streams with unequal primary residuals in both comparisons.
        compare(streams[1::2], reader, 138, 160, all_windows=both, mixed=True)
        compare(streams[::2], reader, 185, 186, all_windows=both, mixed=True)
