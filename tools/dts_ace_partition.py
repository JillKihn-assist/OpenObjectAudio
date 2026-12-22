#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure mid/side endpoints after the first band in the AndroidX ACE stream.

Only the substream boundaries come from ooa_streams. All variants use
unary21 and per-bin-tail. The selected model-1 and model-4 sequences need
no masking estimate. Use their neighbouring explicit controls to choose
two bands to vary in model 0 and 2. Mid-only is a hypothesis, not syntax.
"""
import argparse
from bisect import bisect_right
from collections import Counter
from heapq import nsmallest
from math import log2
from pathlib import Path

from dts_ace_budget import (Bits, MAXIMUM, WIDTH, ace_tables, base_curve, differential,
                            inspect, intervals, read_androidx, step, stream_headers)
from dts_ace_mono import ShapeReader
from dts_ace_refinement import control, width
from extract_dts_ace import PIN


def partitions(reader, h, data, quotas, *, all_windows=False, stop=None, directions=None, spans=None):
    if h.highres or not h.all_mid_side:
        raise ValueError('expected normal-resolution mid/side bands')
    # All active channels are coded. Track the first refinement and the
    # two guaranteed bits per uncoded band separately from the shape budget.
    bits = Bits(h.data, len(h.data) - len(data))
    sizes = [width(b, q) for b, q in enumerate(quotas)]
    bits.read(2 * (sum(sizes) + 21 - h.coded))
    balance = len(data) - sum(quotas) - 2 * (21 - h.coded)
    reorder = reader.centered and (all_windows or not h.short)
    for b, q in enumerate(quotas[:stop]):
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
            vector_start = bits.position
            large, small = max(mid, side), min(mid, side)
            capture = directions is not None and b in directions
            vector = reader.vector(bits, n, log_q4, large, reorder=reorder, direction=capture)
            if capture:
                if index != level or not any(vector):
                    raise ValueError(f'expected nonzero mid-only shape in band {b}')
                directions[b] = vector
            if index not in (0, level):
                small += max(0, large - (bits.position - start) - 3)
                reader.vector(bits, n, log_q4, small, reorder=reorder)
            if spans is not None:
                spans[b] = start, vector_start, bits.position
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


def mid_count(reader, h, start, quotas, stop=None):
    """Count signalled indices, stopping at the first partition with a side component."""
    count = 0
    for _, _, index, level in partitions(reader, h, h.data[start:], quotas, stop=stop):
        if index != level:
            return None
        count += 1
    return count


def two_band_root(reader, h, minimum):
    """Retain all explicit steps and vary the net boosts on bands 16 and 17."""
    target = len(h.data) - h.start - 2 * (21 - h.coded)
    cap = (len(h.data) - 60) // 2

    def base(t):
        return [q + step for q, step in zip(base_curve(t, h.parameter, h.coded), h.adjustments)]

    # Every attainable intercept is between the bare curves with the
    # largest and smallest total boost. Check the VQ floors and ceilings
    # on that interval before treating the other bands as fixed.
    costs = [sum(base(t)) for t in range(8192)]
    low, high = (bisect_right(costs, budget) - 1 for budget in (target - cap, target))
    if (h.model not in (0, 2) or any(q < m for q, m in zip(base(low), minimum))
            or any(q > m for q, m in zip(base(high + 1), MAXIMUM))):
        raise ValueError('unexpected two-band allocation range')
    # Model 2 subtracts one quantum if the initial estimate exceeds it.
    # Charge the smallest pre-discount cost giving each effective boost.
    sx, sy = (step(b, 2) if h.model == 2 else 0 for b in (16, 17))
    w16, w17 = ([width(b, q) for q in range(MAXIMUM[b] + 1)] for b in (16, 17))
    candidates = []
    tested = groups = saturated = 0
    for total in range(cap + 1):
        # At the selected t, removing any excess above a ceiling leaves
        # the same quotas at t and t+1. Check that t+1 is still too costly.
        t = bisect_right(costs, target - total) - 1
        quotas = base(t)
        x, y = quotas[16:18]
        amax, bmax = MAXIMUM[16] - x, MAXIMUM[17] - y
        nx, ny = base(t + 1)[16:18]
        prefix = {}
        for a in range(max(0, total - bmax), min(amax, total) + 1):
            b = total - a
            if total + (sx if a > sx else 0) + (sy if b > sy else 0) > cap:
                continue
            if a == amax or b == bmax:
                lost = max(0, nx + a - MAXIMUM[16]) + max(0, ny + b - MAXIMUM[17])
                if costs[t + 1] + total - lost <= target:
                    continue
                saturated += 1
            tested += 1
            quotas[16], quotas[17] = x + a, y + b
            # At fixed total the initial balance and all quotas before 16
            # agree. Only the combined width can shift the spectral start.
            key = w16[x + a] + w17[y + b]
            if key not in prefix:
                prefix[key] = mid_count(reader, h, h.start, quotas, 16) is not None
            if prefix[key]:
                count = mid_count(reader, h, h.start, quotas)
                if count is not None:
                    candidates.append((a, b, t, quotas.copy(), count))
        groups += len(prefix)
    clipped = sum(q[16] == MAXIMUM[16] or q[17] == MAXIMUM[17] for _, _, _, q, _ in candidates)
    print(f'  target {target}, cap {cap}, intercept {low}..{high}, '
          f'{tested} effective pairs ({saturated} at ceiling), {groups} prefixes, '
          f'{len(candidates)} all-mid candidates ({clipped} at ceiling)')
    return candidates


def two_band_chain(reader, headers, minimum, first, last):
    candidates = two_band_root(reader, headers[first], minimum)
    rejected = {}
    for au in range(first + 1, last + 1):
        h = headers[au]
        if h.model != 4:
            raise ValueError(f'expected differential prediction at AU {au}')
        survivors = []
        for a, b, t, previous, count in candidates:
            bits = Bits(h.data, h.start)
            quotas = [differential(bits, i, previous[i] if i < len(previous) else 0, h.k)
                      for i in range(h.coded)]
            n = mid_count(reader, h, bits.position, quotas)
            if n is not None:
                survivors.append((a, b, t, quotas, count + n))
        if len(survivors) != len(candidates):
            rejected[au] = len(candidates) - len(survivors)
        candidates = survivors
    print(f'  first non-mid AU and counts {rejected}, remaining {len(candidates)}')
    return {(a, b): (t, count) for a, b, t, _, count in candidates}


def mid_directions(reader, h, quotas):
    vectors = {16: None, 17: None}
    list(partitions(reader, h, h.data[h.start:], quotas, stop=18, directions=vectors))
    if None in vectors.values():
        raise ValueError('missing two-band partition')
    return vectors


def direction_check(reader, streams, first, pairs, results):
    """Compare surviving quotas with both same-AU model-1 controls, before synthesis."""
    controls = {}
    for i, headers in enumerate(streams, 1):
        if headers[first].model == 1:
            _, quotas, _ = next(control(headers, first, first, tail=1))
            controls[i] = mid_directions(reader, headers[first], quotas)
    left, right = controls.values()

    def cosine(a, b):
        return sum(x*y for x, y in zip(a, b))

    print(f'AU {first} model-1 controls {tuple(controls)}, '
          f'band 16/17 cosines {[round(cosine(left[b], right[b]), 6) for b in left]}')
    common = results[0].keys() & results[1].keys()
    for pair, survivors in zip(pairs, results):
        h = streams[pair - 1][first]
        scores = {16: {}, 17: {}}
        for boosts, (t, _) in survivors.items():
            quotas = [q + x for q, x in zip(base_curve(t, h.parameter, h.coded), h.adjustments)]
            for b, extra in enumerate(boosts, 16):
                quotas[b] += extra
            for b, v in mid_directions(reader, h, quotas).items():
                scores[b][boosts] = cosine(v, left[b]), cosine(v, right[b])
        for b, row in scores.items():
            for boosts in sorted(common):
                print(f'  pair {pair} band {b} boosts {boosts}, cosines {row[boosts][0]:.6f}, {row[boosts][1]:.6f}')
            if len(row) <= 1:
                continue
            # Score each band separately; the winning boosts can differ.
            weaker = {key: min(value) for key, value in row.items()}
            best = max(weaker.values())
            print(f'  pair {pair} band {b} among {len(row)} candidates, lower cosine '
                  f'{min(weaker.values()):.6f}..{best:.6f}, best at '
                  f'{sorted(key for key, score in weaker.items() if score == best)}')


def tail_alignment(reader, streams, au, reference):
    """Test a shared band 18..19 bit pattern, independent of the model-0/2 estimates."""
    controls = {}
    for pair, headers in enumerate(streams, 1):
        h = headers[au]
        if h.model == 1:
            data, quotas, _ = next(control(headers, au, au, tail=1))
            spans = {}
            codes = list(partitions(reader, h, data, quotas, spans=spans))
            if not h.short or any(x != level for b, _, x, level in codes if b >= 17):
                raise ValueError('expected short-window mid-only control bands')
            controls[pair] = spans

    spans = controls[reference]
    lo, hi = spans[18][0], spans[19][2]
    pattern = streams[reference - 1][au].data[lo:hi]
    word, size = int(pattern, 2), len(pattern)
    print(f'AU {au} band 18..19 alignment hypothesis: pair {reference} payload bits [{lo},{hi}), '
          f'{size} bits, zero-based positions')
    for pair, headers in enumerate(streams, 1):
        data = headers[au].data
        distances = ((bin(word ^ int(data[p:p+size], 2)).count('1'), p)
                     for p in range(len(data) - size + 1))
        best, second = nsmallest(2, distances)
        target = best[1]
        errors = [i for i, bit in enumerate(pattern) if bit != data[target+i]]
        print(f'  pair {pair} (Hamming distance, start) best {best}, runner-up {second}, '
              f'relative differences {errors}')
        if pair in controls:
            # Keep the mid index fixed and allow the entire remaining payload
            # as the vector budget, relaxing the allocation and balance rules.
            _, start, end = controls[pair][17]
            limit = len(data) - start
            ends = []
            for budget in range(limit + 1):
                bits = Bits(data, start)
                reader.vector(bits, WIDTH[17], round(16 * log2(WIDTH[17])), budget)
                ends.append(bits.position)
            hits = [budget for budget, pos in enumerate(ends) if pos == target]
            print(f'    band 17 vector start {start}, current end {end}, budgets 0..{limit}, '
                  f'furthest end {max(ends)}, budgets reaching {target}: {intervals(hits) or "none"}')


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

    minimum = list(map(int, table(4, [23] + [22]*6)[5]))
    reader = ShapeReader(table, centered=True)
    print('Two-band hypothesis: estimates on bands 16/17 only, unary21/per-bin-tail/centered')
    comparisons = []
    for first, last, pairs in ((138, 160, (1, 3)), (185, 186, (2, 4))):
        results = []
        for pair in pairs:
            headers = streams[pair - 1]
            print(f'Pair {pair}, AU {first}..{last}, model {headers[first].model}')
            results.append(two_band_chain(reader, headers, minimum, first, last))
        comparisons.append((first, pairs, results))
        for boosts in sorted(results[0].keys() & results[1].keys()):
            print(f'  Common effective boosts {boosts}')
            for pair, result in zip(pairs, results):
                t, count = result[boosts]
                bands = sum(streams[pair - 1][i].coded for i in range(first, last + 1))
                print(f'    pair {pair} intercept {t}, {count} indices, {bands - count} bands without an index')
    print('Normalized mid VQ directions before reconditioning, hole filling and reshaping')
    for first, pairs, results in comparisons:
        direction_check(reader, streams, first, pairs, results)
    tail_alignment(reader, streams, 185, 3)
