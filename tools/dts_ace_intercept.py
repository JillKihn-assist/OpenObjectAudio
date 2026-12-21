#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Bound the AU 164 ACE intercept using centered mid/side partition endpoints.

Find the highest affordable intercept consistent with the equal-index
and mid-only hypotheses in two AndroidX streams. Replay that adjustment
vector with the other two streams' own budgets and differential codes.
"""
import argparse
from math import log2, prod
from pathlib import Path

from dts_ace_budget import (Bits, MAXIMUM, WIDTH, ace_tables, base_curve, differential, inspect,
                            read_androidx, stream_headers, trajectories)
from dts_ace_masking import prefixes
from dts_ace_mono import ShapeReader
from dts_ace_partition import partitions
from dts_ace_refinement import curve, width
from extract_dts_ace import PIN


def project(reader, h, start, choices, widths):
    """Keep each quota that can reach the final band via mid-only indices."""
    if h.highres or not h.all_mid_side:
        raise ValueError('expected normal-resolution mid/side coding')
    # Each quota has already paid for both first indices. The initial
    # spectral cost may exceed the available bits. Track every possible sum.
    shapes = [[q - 2 * n for q in row] for n, row in zip(widths, choices)]
    suffix = [set() for _ in range(h.coded + 1)]
    suffix[-1].add(0)
    for b in reversed(range(h.coded)):
        suffix[b] = {q + s for q in shapes[b] for s in suffix[b + 1]}

    # At a fixed band, only the bit position and the remaining shape
    # allocation determine further reads. Equal states share continuations.
    states = {(start, s): [] for s in suffix[0]}
    for b, allocations in enumerate(shapes):
        size = WIDTH[b]
        log_size = round(16 * log2(size))
        distance = h.coded - b
        extended = {}
        for (pos, remaining), prior in states.items():
            balance = len(h.data) - pos - remaining
            share = int(balance * 7 / 32) if distance > 4 else int(balance / distance)
            for shape in allocations:
                if remaining - shape not in suffix[b + 1]:
                    continue
                bits = Bits(h.data, pos)
                budget = min(shape + share, len(h.data) - pos)
                if budget > 0:
                    mid, _, index, level = reader.split(bits, 2 * size, log_size + 16, budget,
                                                       b >= 21 - h.ms_mono)
                    if index != level:
                        continue
                    reader.vector(bits, size, log_size, mid, reorder=not h.short)
                key = (bits.position, remaining - shape)
                history = prior + [{shape + 2 * widths[b]}]
                if key in extended:
                    for current, values in zip(extended[key], history):
                        current.update(values)
                else:
                    extended[key] = [s.copy() for s in history]
        states = extended
    return [set.union(*v) for v in zip(*states.values())]


def root_domains(headers, reader):
    root = headers[164]
    capacity, options = trajectories(headers, 164, 184)
    path, = prefixes(headers, 164, capacity, options, count=root.coded)
    domain = [choices for _, choices in path]
    # A single joint first-index sequence fixes the spectral start in
    # each frame. Revisit the chain until all projected sets stabilize.
    while True:
        previous = domain.copy()
        for j, available in enumerate(capacity):
            h = headers[165 + j]
            choices = [{options[b][q][j] for q in values} for b, values in enumerate(domain[:h.coded])]
            widths = []
            for b, row in enumerate(choices):
                n, = {width(b, q) for q in row}
                widths.append(n)
            start = len(h.data) - available + 2 * (sum(widths) + 21 - h.coded)
            valid = project(reader, h, start, choices, widths)
            if not valid:
                raise ValueError(f'no all-mid path at AU {165 + j}')
            for b, row in enumerate(valid):
                domain[b] = {q for q in domain[b] if options[b][q][j] in row}
        if previous == domain:
            return domain


def vectors(choices, budget):
    # Enumerate whole vectors only after charging every band's minimum.
    reserve = [0] * (len(choices) + 1)
    for b in reversed(range(len(choices))):
        reserve[b] = reserve[b + 1] + choices[b][0]

    def walk(b, room):
        if b == len(choices):
            yield ()
            return
        for q in choices[b]:
            if q + reserve[b + 1] > room:
                break
            for rest in walk(b + 1, room - q):
                yield (q, *rest)

    yield from walk(0, budget)


def maximum_intercept(headers, reader):
    domain = root_domains(headers, reader)
    split = headers[165].coded
    print(f'  {prod(map(len, domain[:split]))} combinations for the inherited prefix',
          *[sorted(v) for v in domain[:split]])
    root = headers[164]
    body = root.data[root.start:]
    target = len(body) - 2 * (21 - root.coded)
    # The adjustment cap puts even the lowest possible intercept above
    # all VQ minima. At this root there are no explicit adjustments.
    cap = (len(root.data) - 60) // 2
    floor = curve(root, target - cap)
    if any(root.adjustments):
        raise ValueError('expected model 0 with no explicit adjustments')
    for t in reversed(range(8192)):
        base = base_curve(t, root.parameter, root.coded)
        if sum(base) > target or any(q < m for q, m in zip(base, floor)):
            continue
        choices = [sorted(q for q in row if q >= x) for row, x in zip(domain, base)]
        if not all(choices) or sum(row[0] for row in choices) > target:
            continue
        delta = [n - x for n, x in zip(base_curve(t + 1, root.parameter, root.coded), base)]
        candidates, matches = 0, []
        for v in vectors(choices, target):
            # Check the next intercept at fixed adjustments, including
            # saturation. A feasible next step rules out this intercept.
            if sum(min(m, q + d) for q, d, m in zip(v, delta, MAXIMUM)) <= target:
                continue
            candidates += 1
            if all(x == level for _, _, x, level in partitions(reader, root, body, v)):
                matches.append(v)
        print(f'  Q10 {t}: {len(matches)}/{candidates} all mid at AU 164')
        if matches:
            v, = matches
            extra = [q - x for q, x in zip(v, base)]
            if sum(extra) > cap or any(x >= limit for x, limit in zip(v, MAXIMUM)):
                raise ValueError('need to resolve capped adjustments')
            print(f'  AU 164 adjustments {extra}, balance {target - sum(v)}')
            # Move down one intercept and compensate exactly. A second
            # adjustment vector can yield the same quotas in these streams.
            lower = base_curve(t - 1, root.parameter, root.coded)
            other = [q - x for q, x in zip(v, lower)]
            if sum(other) > cap or curve(root, target - sum(other)) != lower:
                raise ValueError('the adjacent intercept does not reproduce these quotas')
            print(f'  Q10 {t - 1} adjustments for the same quotas {other}')
            return tuple(extra), tuple(other)
    raise ValueError('no matching intercept')


def replay(headers, reader, extra):
    """Recompute the curve and read all differential fields from scratch."""
    root = headers[164]
    budget = len(root.data) - root.start - 2 * (21 - root.coded)
    values = [q + x for q, x in zip(curve(root, budget - sum(extra)), extra)]
    if sum(extra) > (len(root.data) - 60) // 2 or any(q + 1 > m for q, m in zip(values, MAXIMUM)):
        raise ValueError('transferred adjustments may clip')
    total = endpoints = 0
    for au in range(164, 185):
        h = headers[au]
        bits = Bits(h.data, h.start)
        if au > 164:
            values = [differential(bits, b, values[b] if b < len(values) else 0, h.k)
                      for b in range(h.coded)]
        for _, _, index, level in partitions(reader, h, h.data[bits.position:], values):
            total += 1
            endpoints += index == level
    return endpoints, total


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams built with DTS-UHD ACE')
    parser.add_argument('--androidx', type=Path, required=True, help='demuxed AndroidX DTS-UHD sample')
    parser.add_argument('--pdf', type=Path, required=True, help=PIN['standard'])
    args = parser.parse_args()
    data = read_androidx(args.androidx)
    rows = inspect(args.tool, data)
    table = ace_tables(args.pdf)
    centered = ShapeReader(table, centered=True)
    component = ShapeReader(table, component=True)
    streams = {i: stream_headers(rows, data, i) for i in range(1, 5)}
    print('Assumptions: unary21, per-bin-tail, centered, equal first indices in bands 0..19, mid-only')
    results = set()
    for i in (2, 4):
        print(f'Fit pair {i}')
        results.add(maximum_intercept(streams[i], centered))
    (extra, other), = results
    for i, headers in streams.items():
        for profile, reader in [('centered', centered), ('component', component)]:
            n, total = replay(headers, reader, extra)
            print(f'AU 164..184 pair {i} {profile}: {n}/{total} mid-only')
        n, total = replay(headers, centered, other)
        print(f'AU 164..184 pair {i} centered, alternative adjustments: {n}/{total} mid-only')
