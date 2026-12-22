#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Test log-RMS masking hypotheses on independent AndroidX ACE streams.

Use unary21 and per-bin-tail. The prefix tests compare first indices
without reading spectral partitions. The two-band tests use centered
vectors and require pure-mid indices. Both allow negative balances.
"""
import argparse
from bisect import bisect_right
from collections import defaultdict
from fractions import Fraction
from itertools import product
from pathlib import Path

from dts_ace_budget import (Bits, InvalidGolomb, MAXIMUM, WIDTH, ace_tables, base_curve,
                            differential, inspect, intervals, prediction_tables, read_androidx,
                            step, stream_headers, trajectories)
from dts_ace_model2 import propagate_levels, refinement_paths, successor_map
from dts_ace_mono import ShapeReader, intercept, predict, quotas
from dts_ace_partition import two_band_chain
from dts_ace_refinement import control, curve, width
from extract_dts_ace import PIN


PREFIX = 9


def controls(headers, first, last):
    for au, (body, values, _) in enumerate(control(headers, first, last, 1), first):
        sizes = [width(b, q) for b, q in enumerate(values)] + [1] * (21 - len(values))
        yield au, (sizes, len(headers[au].data) - len(body))


def rms_bounds(headers, tables, last, refinements):
    start = [[x] * 42 for x in (-21 * 32 * 1024, 21 * 32 * 1024)]
    for levels in propagate_levels(headers, tables, range(94, last + 1), start, refinements):
        yield list(map(max, levels[::2], levels[1::2]))


def equal_indices(bits, sizes):
    return all(bits.read(n) == bits.read(n) for n in sizes)


def prefixes(headers, au, capacity=(), options=None, *, count=PREFIX):
    """Enumerate joint width sequences and keep all compatible root quotas."""
    root = headers[au]
    bodies = [root.data[root.start:]] + [headers[j].data[-c:] for j, c in enumerate(capacity, au + 1)]
    for j in range(au, au + len(bodies)):
        row = headers[j]
        if row.symbols[:2 * count:2] != row.symbols[1:2 * count:2]:
            raise ValueError(f'expected matching primary residuals at AU {j}')
    target = len(bodies[0]) - 2 * (21 - root.coded)
    floor = curve(root, target - (len(root.data) - 60) // 2)
    paths = [((0,) * len(bodies), [])]
    for b in range(count):
        groups = defaultdict(set)
        for q in range(floor[b], MAXIMUM[b] + 1):
            following = options[b][q] if options else []
            # The per-bin-tail profile uses one bit on an uncoded band.
            groups[tuple(width(b, x) if x else 1 for x in [q, *following])].add(q)
        extended = []
        for positions, history in paths:
            for sizes, candidates in groups.items():
                if all(equal_indices(Bits(data, p), [n]) for data, p, n in zip(bodies, positions, sizes)):
                    ends = tuple(p + 2 * n for p, n in zip(positions, sizes))
                    extended.append((ends, history + [(sizes[0], candidates)]))
        paths = extended
    return [path for _, path in paths]


def spread(headers, tables):
    """Bound the output ratio of an asymmetric max-spreading masker."""
    root = headers[164]
    refinements = dict(controls(headers, 161, 162))
    ratios = []
    # Allow every late index, every refinement beyond band 8 and every
    # primary history consistent with the two model-1 anchors.
    for path in prefixes(headers, 163):
        sizes = [n for n, _ in path] + [0] * (21 - PREFIX)
        refinements[163] = sizes, headers[163].start
        low, high = rms_bounds(headers, tables, 164, refinements)
        if low[7] <= max(high[:7]) or low[8] <= max(high[7:8] + high[9:]):
            raise ValueError('expected band 7 to dominate lower bands and band 8 to be the peak')
        ratios.append(max(1, Fraction(high[7] - low[6], low[8] - high[7])))

    paths = prefixes(headers, 164, *trajectories(headers, 164, 166))
    q0, q7, q8 = (sorted(set.union(*(p[b][1] for p in paths))) for b in (0, 7, 8))
    if any(root.adjustments) or max(q7) >= MAXIMUM[7] or max(q8) >= MAXIMUM[8]:
        raise ValueError('unadjusted base plus masking must be below the quota ceiling')
    target = len(root.data) - root.start - 2 * (21 - root.coded)
    floor = curve(root, target - (len(root.data) - 60) // 2)
    ceiling = curve(root, target)
    # For raw levels u7 <= r*u8, the 16/32-bin conversion and the
    # pro-rata floors imply 2*A7 < r*(A8+2). The per-bin caps agree.
    bounds = []
    for t in range(8192):
        x, y = base_curve(t, root.parameter, PREFIX)[7:9]
        if floor[7] <= x <= ceiling[7] and floor[8] <= y <= ceiling[8]:
            bounds.append(Fraction(2 * (min(q7) - x), max(q8) - y + 2))
    print(f'  AU 163: {len(ratios)} width prefixes, AU 164..166: {len(paths)} joint prefixes')
    print(f'  AU 164 quotas: band 7 {intervals(q7)}, band 8 {intervals(q8)}')
    # An envelope seeded with the first band's own level gives zero
    # initial boost for every decay constant. Raising other bands can
    # only lower the intercept from the unadjusted ceiling.
    print(f'  Band 0 quotas {intervals(q0)}, unboosted ceiling {ceiling[0]}, '
          f'minimum boost {min(q0) - ceiling[0]}')
    print(f'  Spread ratio <= {max(ratios)}, required > {min(bounds)}')


def threshold_fit(headers, tables):
    """Project all fixed thresholds onto the next frame's first indices."""
    root, successor = headers[138], headers[139]
    low, high = rms_bounds(headers, tables, 138, dict(controls(headers, 93, 137)))
    if low != high or not successor.equal_residuals:
        raise ValueError('expected exact pooled RMS and matching successor residuals')
    # Outside this interval every raw adjustment is saturated or zero.
    first = min(r - (1024 * m + 2 * w - 1) // (2 * w) for r, m, w in zip(low, MAXIMUM, WIDTH))
    last = max(high)
    cap = (len(root.data) - 60) // 2
    target = len(root.data) - root.start - 2 * (21 - root.coded)
    bases = [base_curve(t, root.parameter, root.coded) for t in range(8192)]
    costs = list(map(sum, bases))
    valid = []
    for threshold in range(first, last + 1):
        raw = [min(m, max(0, r - threshold) * 2 * w // 1024) for r, m, w in zip(low, MAXIMUM, WIDTH)]
        divisor = max(cap, sum(raw))
        extra = [x * cap // divisor + y for x, y in zip(raw[:root.coded], root.adjustments)]
        t = bisect_right(costs, target - sum(extra)) - 1
        initial = [x + y for x, y in zip(bases[t], extra)]
        if (any(q < m for q, m in zip(initial, tables[3])) or
                any(x + y > m for x, y, m in zip(bases[t + 1], extra, MAXIMUM))):
            raise ValueError('threshold search needs VQ clipping')
        bits = Bits(successor.data, successor.start)
        # A different reference can change the end of the differential field.
        try:
            values = [differential(bits, b, initial[b], successor.k) for b in range(successor.coded)]
        except InvalidGolomb:
            continue
        if equal_indices(bits, [width(b, q) for b, q in enumerate(values[:PREFIX])]):
            valid.append(threshold)
    print(f'  AU 138..139: thresholds {first}..{last}, equal prefix at {intervals(valid)}')
    return set(valid)


def mono_check(headers, tables, thresholds):
    history = [(-21 * 32 * 1024, 21 * 32 * 1024)] * 21
    for au in range(94, 165):
        levels = predict(headers[au], history, tables)
        history = [(a - 512, b + 512) for a, b in levels]
    high = [z + offset for (_, z), offset in zip(levels, tables[0])]
    b, = [j for j, r in enumerate(high) if r > min(thresholds)]
    limit = (high[b] - min(thresholds)) * WIDTH[b] // 1024
    print(f'  Mono AU 164: peak <= {high[b]} Q10, band {b} adjustment 0..{limit}')
    root, successor = headers[164], headers[165]
    results = set()
    for amount in range(limit + 1):
        extra = [0] * root.coded
        extra[b] = amount
        t = intercept(root, tables[3], extra)
        initial = quotas(root, tables[3], extra, t)
        bits = Bits(successor.data, successor.start)
        for j in range(successor.coded):
            start = bits.position
            try:
                differential(bits, j, initial[j], successor.k, channels=1)
            except InvalidGolomb:
                results.add((j, initial[j], start, successor.data[start:bits.position]))
                break
        else:
            results.add(('valid',))
    print('  AU 165 failures (band, reference, start, code) or valid:', sorted(results, key=str))


def model_two_check(headers, tables, thresholds):
    capacity, options = trajectories(headers, 164, 184)
    paths = list(refinement_paths(headers, capacity, options))
    # The preceding suffix was rebuilt from zero; only its offset and the
    # last inherited band's widths still depend on the root allocation.
    path, = [p for p in paths if equal_indices(Bits(headers[184].data, p[184][1]), p[184][0])]
    low, high = rms_bounds(headers, tables, 185, path)
    root, successor = headers[185], headers[186]
    predicted, pos = successor_map(successor)
    target = len(root.data) - root.start - 2 * (21 - root.coded)

    def extra(levels, threshold):
        raw = [max(0, r - threshold) * 2 * w // 1024 for r, w in zip(levels, WIDTH)]
        if sum(raw) > (len(root.data) - 60) // 2 or any(q > m for q, m in zip(raw, MAXIMUM)):
            raise ValueError('threshold requires proportional or band clipping')
        return [q - step(b, 2) if q > step(b, 2) else q for b, q in enumerate(raw)]

    lower, upper = extra(low, max(thresholds)), extra(high, min(thresholds))
    active = [b for b, x in enumerate(upper) if x]
    if any(b < PREFIX or b >= root.coded or lower[b] <= step(b, 2) for b in active):
        raise ValueError('need the upper branch of the model-2 discount outside the prefix')
    # At every smaller total the intercept is higher. Even taking the
    # highest base with the largest extra must leave both bands unclipped.
    if any(x + y + 1 > m for x, y, m in zip(curve(root, target), upper, MAXIMUM)):
        raise ValueError('adjustments can saturate the base curve')
    matching = []
    for total in range(sum(upper) + 1):
        q = curve(root, target - total)[:PREFIX]
        following = [predicted[b][x] for b, x in enumerate(q)]
        if (equal_indices(Bits(root.data, root.start), [width(b, x) for b, x in enumerate(q)]) and
                equal_indices(Bits(successor.data, pos), [width(b, x) for b, x in enumerate(following)])):
            matching.append(total)
    print(f'  AU 184: 1 of {len(paths)} suffix paths, AU 185 adjustments at {active}: '
          f'{sum(lower)}..{sum(upper)}, matching AU 185/186 totals up to {sum(upper)}: {intervals(matching)}')
    return paths


def common_estimates(reader, streams, minimum, pairs, first, last):
    """Invert the model-2 discount only after checking the two quota ceilings."""
    controls = []
    for pair in pairs:
        print(f'Pair {pair}, AU {first}..{last}')
        headers = streams[pair]
        controls.append(two_band_chain(reader, headers, minimum, first, last))
    roots = [streams[i][first] for i in pairs]
    cap = min((len(h.data) - 60) // 2 for h in roots)
    estimates = []
    for net in sorted(controls[0].keys() & controls[1].keys()):
        for h, solutions in zip(roots, controls):
            t, _ = solutions[net]
            base = base_curve(t, h.parameter, h.coded)
            if any(base[b] + h.adjustments[b] + x >= MAXIMUM[b] for b, x in enumerate(net, 16)):
                raise ValueError('a saturated quota conceals additional estimates')
        possible = []
        for b, x in enumerate(net, 16):
            s = step(b, 2) if roots[0].model == 2 else 0
            # At or below one quantum the undiscounted value may also fit.
            possible.append([a for a in sorted({x, x + s})
                             if a <= MAXIMUM[b] and a - (s if a > s else 0) == x])
        raw = list(product(*possible))
        # Table 9-63: scaling two nonzero estimates to the cap and
        # flooring both leaves at least cap-1 bits before any discount.
        if any(sum(v) >= cap - 1 for v in raw):
            raise ValueError('cannot exclude proportional scaling')
        print(f'  AU {first} common net {net}, before discount {raw}, scaled total would be >= {cap - 1}')
        estimates.extend(raw)
    return estimates


def channels(values):
    left, right = values[::2], values[1::2]
    return left, right, list(map(max, left, right))


def rise_margin(early_low, early_high, late_low, late_high):
    rise = late_low[16] - early_high[16]
    other = max(y - x for b, (x, y) in enumerate(zip(early_low, late_high)) if b != 16)
    return rise - max(0, other)


def two_band_bounds(streams, tables, reader, paths):
    print('Two-band estimates at 16/17 only, shared within each pair group, centered, pure mid')
    early = common_estimates(reader, streams, tables[3], (1, 3), 138, 160)
    late = common_estimates(reader, streams, tables[3], (2, 4), 185, 186)
    start = [[x] * 42 for x in (-21 * 32 * 1024, 21 * 32 * 1024)]
    bounds = [propagate_levels(h, tables, range(94, 139), start, dict(controls(h, 93, 137)))
              for h in (streams[1], streams[3])]
    low = channels(list(map(min, *(l for l, _ in bounds))))
    high = channels(list(map(max, *(r for _, r in bounds))))

    # M_i = a M_{i-1} + (1-a) R_i on rises, seeded below the prefix
    # maximum. The two 48-bin bands share a and gain g. For y_i=g(R_i-M_i),
    # y16 <= y15 * (1 + rise16/rise15), with y15 < 1 before flooring.
    rises = [(l[15] - max(r[:15]), r[16] - l[15]) for l, r in zip(low, high)]
    limits = [(b + a - 1) // a for a, b in rises]
    print('  AU 138 L/R/pooled: Q10 rises (15 lower, 16 upper)', rises,
          'same-width causal IIR band 16 upper bounds', limits)

    # If band 16 has the largest nonnegative rise d then R' <= R+d.
    # Any fixed monotone masker with M(R+d) <= M(R)+d preserves or
    # increases the excess at 16. Keep correlated suffix widths together.
    for pair, choices in paths.items():
        h = streams[pair]
        prior = propagate_levels(h, tables, range(94, 182), start, {}, final_rms=False)
        margins = []
        for p in choices:
            lo, hi = propagate_levels(h, tables, range(182, 186), prior, p)
            margins.append([rise_margin(*levels) for levels in zip(low, high, channels(lo), channels(hi))])
        print(f'  AU 185 pair {pair}: {len(choices)} paths, minimum band 16 lead over other rises '
              f'(L/R/pooled Q10) {list(map(min, zip(*margins)))}')
    print('  Band 16 before discount: AU 138 minimum', min(x for x, _ in early),
          'AU 185 maximum', max(x for x, _ in late))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams built with DTS-UHD ACE')
    parser.add_argument('--androidx', type=Path, required=True, help='demuxed AndroidX DTS-UHD sample')
    parser.add_argument('--pdf', type=Path, required=True, help=PIN['standard'])
    args = parser.parse_args()
    data = read_androidx(args.androidx)
    packets = inspect(args.tool, data)
    table = ace_tables(args.pdf)
    tables = prediction_tables(table)
    streams = [stream_headers(packets, data, i) for i in range(5)]
    print('Assumptions: unary21, per-bin-tail and equal first L/R indices in the indicated bands')
    for i in range(1, 5):
        print(f'Stereo pair {i}')
        spread(streams[i], tables)
    for i in (2, 4):
        _, (sizes, pos) = list(controls(streams[i], 138, 139))[-1]
        print(f'Control pair {i} AU 139 equal prefix:',
              equal_indices(Bits(streams[i][139].data, pos), sizes[:PREFIX]))
    candidates = []
    for i in (1, 3):
        print(f'Stereo pair {i}')
        candidates.append(threshold_fit(streams[i], tables))
    common = set.intersection(*candidates)
    print('Shared thresholds:', intervals(sorted(common)))
    mono_check(streams[0], tables, common)
    paths = {}
    for i in (2, 4):
        print(f'Stereo pair {i}')
        paths[i] = model_two_check(streams[i], tables, common)
    two_band_bounds(streams, tables, ShapeReader(table, centered=True), paths)
