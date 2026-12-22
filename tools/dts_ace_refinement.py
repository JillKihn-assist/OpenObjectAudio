#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare first lognorm refinement rules in the AndroidX DTS-UHD stream.

ooa_streams supplies stream boundaries only. Stereo model 4 starting at a
sync AU and model 1 both determine quotas without an assumed masking model.
We compare left/right codes and the first mid/side partition at those offsets,
then bound the mono model-0 allocation using later differential codes.
"""
import argparse
from fractions import Fraction
from pathlib import Path

from dts_ace_budget import (Bits, InvalidGolomb, MAXIMUM, MONO_MAXIMUM, WIDTH, base_curve,
                            differential, inspect, intervals, propagate, read_androidx,
                            stream_headers, trajectories)


# TS 103 491 Tables 10-4 and 10-11, 48 kHz, Q10.
DELTA = [-1152]*8 + [-640]*3 + [-128]*4 + [128, 128, 512, 640, 1024, 1088]
BOOST = [384]*8 + [512]*3 + [640]*4 + [696, 752, 808, 864, 920, 960]


def curve(root, target, channels=2):
    """Tables 9-61..62 for the 20 or 21 coded bands of the selected roots."""
    # Only model 1 carries explicit adjustments in these comparisons.
    def quotas(t):
        return [x + y for x, y in zip(base_curve(t, root.parameter, root.coded, channels), root.adjustments)]

    lo, hi = 0, 8192
    while hi - lo > 1:
        mid = (hi + lo) // 2
        if sum(quotas(mid)) <= target:
            lo = mid
        else:
            hi = mid
    result = quotas(lo)
    # Table 10-4. Every selected quota reaches the largest applicable VQ floor.
    floor = 30 if root.coded == 21 else 28
    maximum = MONO_MAXIMUM if channels == 1 else MAXIMUM
    if min(result) < floor or any(x > m for x, m in zip(quotas(hi), maximum)):
        raise ValueError('curve needs VQ clipping')
    return result


def control(headers, first, last, tail):
    """Model 4 starts from zero at both sync points. Model 1 uses unary21."""
    previous = [0] * 21
    for au in range(first, last + 1):
        header = headers[au]
        bits = Bits(header.data, header.start)
        if header.model == 1:
            quotas = curve(header, len(header.data) - header.start - 2 * tail * (21 - header.coded))
        elif header.model == 4:
            quotas = [differential(bits, b, previous[b], header.k) for b in range(header.coded)]
        else:
            raise ValueError(f'unexpected allocation model at AU {au}')
        if not header.first_mid_side:
            raise ValueError(f'expected an initial mid/side band at AU {au}')
        previous = quotas + [0] * (21 - header.coded)
        yield header.data[bits.position:], quotas, header.equal_residuals


def width(b, q, per_bin=True, low=2, middle=1, channels=2):
    # Tables 9-70..71. Keep the numerator scaled by 1024 * bins to avoid
    # any rounding before the final conversion to whole bits per channel.
    bins = channels * WIDTH[b]
    v = 1024 * q + DELTA[b] * bins
    scale = 1024 * bins
    factor = low if v < 2 * scale else middle if v < 3 * scale else 0
    v += BOOST[b] * factor * (bins if per_bin else 1)
    return max(0, min(8, q // channels, (v + scale // 2) // scale))


def first_partition_bits(budget):
    # Tables 9-89, 9-94..95. Two 8-bin components: N=16, logN=4.
    # The last uniform symbol is an all-one code of ceil(log2(levels+1)) bits.
    exponent = min(16 * (budget - 2), 16 * budget // 15 + 16)
    if exponent < 8:
        return 1
    if exponent >= 128:
        return 9
    exp_q9 = round(512 * 2 ** ((exponent % 16) / 16))
    levels = ((exp_q9 >> (9 - exponent // 16)) + 1) & ~1
    return levels.bit_length()


def compare(group, tail, per_bin=True, low=2, middle=1):
    different = errors = pairs = total = mismatches = 0
    tail_errors = tail_pairs = mid_only = 0
    for data, quotas, _ in group:
        bits = Bits(data)
        unequal = 0
        for b, q in enumerate(quotas):
            n = width(b, q, per_bin, low, middle)
            if n:
                diff = bits.read(n) ^ bits.read(n)
                pairs += 1
                unequal += diff != 0
                total += n
                errors += bin(diff).count('1')
        different += unequal
        mismatches += unequal != 0
        count = 21 - len(quotas)
        if tail:
            for _ in range(count):
                tail_errors += bits.read(tail) != bits.read(tail)
                tail_pairs += 1
        balance = len(data) - sum(quotas) - 2 * count * tail
        share = int(balance * 7 / 32)
        budget = quotas[0] - 2 * width(0, quotas[0], per_bin, low, middle) + share
        n = first_partition_bits(budget)
        mid_only += bits.read(n) == (1 << n) - 1
    suffix = f', tail codes {tail_errors}/{tail_pairs}' if tail else ''
    return (f'unequal streams {mismatches}/{len(group)}, codes {different}/{pairs}, '
            f'bits {errors}/{total}{suffix}, '
            f'first partition mid-only {mid_only}/{len(group)}')


def equivalent_multipliers(group):
    # Intersect the rounding interval for each observed width, taking the
    # lower and upper clamps into account. These bounds concern widths only.
    bounds = [[0, float('inf')], [0, float('inf')]]
    for _, quotas, _ in group:
        for b, q in enumerate(quotas):
            v = Fraction(1024 * q, 2 * WIDTH[b]) + DELTA[b]
            if v >= 3072:
                continue
            n = width(b, q)
            interval = bounds[v >= 2048]
            if n > 0:
                interval[0] = max(interval[0], (1024 * n - 512 - v) / BOOST[b])
            if n < min(8, q // 2):
                interval[1] = min(interval[1], (1024 * n + 512 - v) / BOOST[b])
    print('Same widths for low and middle multipliers:', *(f'[{a}, {b})' for a, b in bounds))


def witness(headers, capacity, options, head):
    """Check one candidate through all the model-4 deltas and first partitions."""
    root = headers[164]
    extra = head + [0] * (root.coded - len(head))
    if sum(extra) > (len(root.data) - 60) // 2:
        raise ValueError('adjustments exceed the model-0 cap')
    budget = len(root.data) - root.start - 2
    base = curve(root, budget - sum(extra))
    initial = [a + b for a, b in zip(base, extra)]
    if any(q > limit for q, limit in zip(initial, MAXIMUM)):
        raise ValueError('candidate requires VQ clipping')
    predicted = zip(*(choices[q] for choices, q in zip(options, initial + [0])))
    trace = []
    for au, (remaining, vector) in enumerate(zip([budget + 2] + capacity, [initial, *predicted]), 164):
        row = headers[au]
        data = row.data[-remaining:]
        widths = [width(b, vector[b]) for b in range(row.coded)]
        balance = remaining - sum(vector) - 2 * (21 - row.coded)
        pos = 2 * (sum(widths) + 21 - row.coded)
        n = first_partition_bits(vector[0] - 2 * widths[0] + balance * 7 // 32)
        if balance < 0 or not row.first_mid_side or data[pos:pos+n] != '1' * n:
            raise ValueError(f'candidate failed at AU {au}')
        trace.append((widths, balance))
        if au == 165:
            print(f'  adjustments {head}, AU 164 quotas {initial[:4]}, AU 165 {vector[:4]}, '
                  f'first partition {n} bits')
    return trace


def mask_constraints(headers):
    """Intersect independent per-band minima and equal-code hypotheses."""
    root = headers[164]
    if any(root.adjustments) or not root.equal_residuals or not root.first_mid_side:
        raise ValueError('unexpected AU 164 control fields')
    capacity, options = trajectories(headers, 164, 184)
    # Reserve one bit per channel for each uncoded band before searching.
    target = len(root.data) - root.start - 2
    floors = curve(root, target - (len(root.data) - 60) // 2)
    minima = []
    for b, floor in enumerate(floors):
        options[b] = {q: v for q, v in options[b].items() if q >= floor}
    for choices in options:
        minima.append(list(map(min, zip(*choices.values()))))
    margins = [cap - 2 * (21 - headers[au].coded) - sum(costs)
               for au, (cap, costs) in enumerate(zip(capacity, zip(*minima)), 165)]

    data = root.data[root.start:]
    candidates, paths = [], [()]
    for b in range(root.coded):
        limits = [m + slack for m, slack in zip(minima[b], margins)]
        valid = [q for q, v in options[b].items() if all(x <= y for x, y in zip(v, limits))]
        candidates.append(valid)
        widths = sorted({width(b, q) for q in valid})
        # Each prefix fixes the next two indices, left before right.
        extensions = []
        for path in paths:
            pos = 2 * sum(path)
            for n in widths:
                if data[pos:pos+n] == data[pos+n:pos+2*n]:
                    extensions.append(path + (n,))
        paths = extensions

    print(f'AU 164: {len(paths)} equal-code width vectors after independent budget bounds')
    possible = []
    for path in paths:
        quotas = [[q for q in choices if width(b, q) == path[b]]
                  for b, choices in enumerate(candidates)]
        # Nonnegative balance can only increase the first spectral budget.
        minimum = first_partition_bits(min(quotas[0]) - 2 * path[0])
        bits = Bits(data, 2 * (sum(path) + 1))
        if sum(map(min, quotas)) > target or bits.read(minimum) != (1 << minimum) - 1:
            continue
        possible.append(path)
        print(f'  possible mid-only first partition at bit {root.start + 2 * (sum(path) + 1)}, '
              f'widths {path}')
        for b in (0, 2, 5, 6, 7):
            print(f'  band {b}: necessary quotas {intervals(quotas[b])}')

    first = witness(headers, capacity, options, [25, 0, 0, 6, 0, 25, 33, 42, 50])
    other = witness(headers, capacity, options, [24, 0, 0, 7, 0, 25, 33, 42, 50])
    if first != other or tuple(first[0][0]) not in possible:
        raise ValueError('the two candidates should share first refinement widths and balances')
    print('  identical AU 164..184 first refinement widths and balances:', [b for _, b in first])


def mono_paths(chain, floor):
    # Unlike stereo, changing a quota can change the next code's start.
    # Keep separate branches for each tuple of bit positions across the AUs.
    paths = [(tuple(h.start for h in chain), [])]
    prefixes = []
    for b in range(max(h.coded for h in chain)):
        if b == 10:
            prefixes = sorted({starts[:2] for starts, _ in paths})
        expanded = []
        for starts, bands in paths:
            groups = {}
            # The first AU drops any reference beyond its coded region.
            choices = range(floor[b], MONO_MAXIMUM[b] + 1) if b < chain[0].coded else [0]
            for q in choices:
                try:
                    quotas, ends = propagate(chain, starts, b, q, channels=1)
                except InvalidGolomb:
                    continue
                groups.setdefault(ends, {})[q] = quotas[-1]
            expanded.extend((ends, bands + [costs]) for ends, costs in groups.items())
        paths = expanded
    return paths, prefixes


def mono_head(base, bands, exclusive):
    """Minimize the final cost for a fixed intercept and differential code path."""
    # For each prefix retain the cheapest (cost, quotas) ending in a
    # boosted or unboosted band. Only the latter can precede a strict peak.
    states = {False: (0, ())}
    for x, costs in zip(base, bands):
        best = min(states.values())
        prior = states.get(False) if exclusive else best
        states = {}
        if x in costs:
            states[False] = best[0] + costs[x], best[1] + (x,)
        higher = min(((c, q) for q, c in costs.items() if q > x), default=None)
        if prior and higher:
            cost, quota = higher
            states[True] = prior[0] + cost, prior[1] + (quota,)
        if not states:
            return None
    return min(states.values())


def mono_neighbours(root, chain, floor, cap):
    """Bound AU 172 without imposing a sign on any initial balance."""
    target = len(root.data) - root.start
    n = chain[0].coded  # AU 165 drops all later bands.
    window = chain[:172 - 164]
    paths, _ = mono_paths(window, floor)
    last = window[-1]
    tail = 21 - last.coded
    # The first n base quotas already exceed their VQ floors at 4096.
    # Each distinct prefix gives one lower bound. Keep its largest
    # intercept as a candidate when constructing an attainable example.
    prefixes = {}
    for t in range(4096, 8192):
        base = base_curve(t, root.parameter, root.coded, channels=1)
        if sum(base) > target:
            break
        prefixes[tuple(base[:n])] = (t, base)
    print(f'Mono AU 172: AU 164 Q10 intercept 4096..{t-1}, {len(prefixes)} distinct {n}-band prefixes, '
          f'{len(paths)} paths, {tail} uncoded bands at one bit each')
    for exclusive in (True, False):
        candidates = []
        for ends, bands in paths:
            available = len(last.data) - ends[-1] - tail
            fixed = sum(costs[0] for costs in bands[n:])
            for head, (t, base) in prefixes.items():
                best = mono_head(head, bands, exclusive)
                if best:
                    cost, quotas = best
                    candidates.append((cost + fixed - available, -t, quotas, base, available))

        # The bound relaxed the root's total cost. Certify it with a
        # payable allocation, putting spare bits in the dropped final band.
        candidates.sort()
        lower = candidates[0][0]
        for excess, neg_t, quotas, base, available in candidates:
            remaining = target - sum(quotas) - sum(base[n:])
            if excess != lower or remaining < 0:
                continue
            initial = list(quotas) + base[n:]
            initial[-1] += remaining
            extra = [x - y for x, y in zip(initial, base)]
            if sum(extra) > cap or initial[-1] > MONO_MAXIMUM[-1]:
                continue
            if curve(root, target - sum(extra), channels=1) == base:
                break
        else:
            raise ValueError('no witness for the mono lower bound')
        previous, balances = initial, []
        for h in chain:
            bits = Bits(h.data, h.start)
            previous = [differential(bits, b, previous[b] if b < len(previous) else 0, h.k, 1)
                        for b in range(h.coded)]
            balances.append(len(h.data) - bits.position - sum(previous) - (21 - h.coded))
        if balances[len(window) - 1] != -lower:
            raise ValueError('mono witness differs from the differential projection')
        label = 'exclusive' if exclusive else 'allowed'
        print(f'  adjacent boosts {label}, minimum {available + lower} coded bits, {available} available, '
              f'best initial balance {-lower:+d}')
        print(f'  AU 164 intercept {-neg_t}, adjustments {[(b, x) for b, x in enumerate(extra) if x]}')
        print(f'  AU 165..184 balances {balances}')


def mono_constraints(headers):
    """Check AU 164 against a nonnegative AU 168 balance and independently bound AU 172."""
    root = headers[164]
    chain = [headers[i] for i in range(165, 185)]
    if root.model != 0 or root.coded != 21 or any(root.adjustments) or any(h.model != 4 for h in chain):
        raise ValueError('unexpected mono prediction chain')
    # The first trial intercept (4 bits/bin) fits even with the whole
    # adjustment cap and every Table 10-4 VQ minimum charged.
    target = len(root.data) - root.start
    floor = base_curve(4096, root.parameter, root.coded, channels=1)
    minimum = [2]*8 + [3]*3 + [6]*4 + [8]*2 + [14, 17, 28, 30]
    cost = sum(map(max, floor, minimum))
    cap = (len(root.data) - 60) // 2
    if cost + cap > target:
        raise ValueError('first curve trial may exceed the mono budget')
    print(f'Mono AU 164 slope {root.parameter}, first trial <= {cost} + {cap} of {target} bits')
    paths, prefixes = mono_paths(chain[:4], floor)
    for p, q in prefixes:
        print(f'  band 10 prefixes at AU 165 bit {p}: {chain[0].data[p:p+6]}, '
              f'AU 166 bit {q}: {chain[1].data[q:q+6]}')

    # Ignore the cost of uncoded bands. Reserving tail bits only tightens
    # this necessary condition. The per-band minima may be incompatible.
    valid = {7: set(), 10: set()}
    for ends, bands in paths:
        budget = len(headers[168].data) - ends[-1]
        minima = [min(costs.values()) for costs in bands]
        slack = budget - sum(minima)
        print(f'Mono AU 165..168 ends {ends}, AU 168 budget {budget}, minimum {sum(minima)} {minima}')
        for b in valid:
            valid[b].update(q for q, cost in bands[b].items() if cost <= minima[b] + slack)
    for b, quotas in valid.items():
        print(f'  AU 164 mono band {b}, necessary quotas {intervals(sorted(quotas))}')
    ceiling = curve(root, target, channels=1)
    # Table 10-4: offset - 0.5 log2(width) falls by 16 Q10 units at 7 -> 8.
    gap = root.primary[0][4][0] - root.primary[0][3][1] - 16
    print(f'  band 7 base <= {ceiling[7]}, adjustment >= {min(valid[7]) - ceiling[7]}, '
          f'log RMS rise to band 8 >= {gap} Q10 units')
    mono_neighbours(root, chain, floor, cap)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams built with DTS-UHD ACE')
    parser.add_argument('--androidx', type=Path, required=True, help='demuxed AndroidX DTS-UHD sample')
    args = parser.parse_args()
    data = read_androidx(args.androidx)
    rows = inspect(args.tool, data)
    pairs = [stream_headers(rows, data, i) for i in range(1, 5)]
    positive = []
    for first, last in ((187, 233), (161, 162), (93, 137)):
        for tail in (0, 1, 2):
            group = [frame for pair in pairs for frame in control(pair, first, last, tail)]
            if not tail:
                print(f'AU {first}..{last}, equal primary residuals '
                      f'{sum(equal for _, _, equal in group)}/{len(group)}')
                print('  per-band:', compare(group, 0, False, 4))
            if tail == 1 and first != 93:
                positive.extend(group)
            print(f'  per-bin tail={tail}:', compare(group, tail))
    print('Two boost units, five low and two middle multipliers, one tail bit per channel')
    for per_bin in (False, True):
        for low in range(5):
            for middle in range(2):
                print(f'  {"bin" if per_bin else "band"} {low},{middle}:',
                      compare(positive, 1, per_bin, low, middle))
    equivalent_multipliers(positive)
    mask_constraints(pairs[0])
    mono_constraints(stream_headers(rows, data, 0))


if __name__ == '__main__':
    main()
