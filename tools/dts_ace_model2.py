#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check neighbouring-band estimates against AndroidX model-0 and model-2 streams.

Under unary21 and per-bin-tail, bound initial deficits even if negative
balances and unequal first indices are allowed. Only the packet boundaries
come from ooa_streams. The separate symmetry comparison adds assumptions.
"""
import argparse
from itertools import product
from pathlib import Path

from dts_ace_budget import (Bits, MAXIMUM, WIDTH, ace_tables, base_curve, differential, inspect,
                            intervals, prediction_tables, read_androidx, step, stream_headers, trajectories)
from dts_ace_refinement import control, curve, width
from extract_dts_ace import PIN


def model_zero(headers, tables, capacity, options):
    """Bands 4..7 must lie on the same unadjusted curve if RMS keeps rising."""
    root = headers[164]
    target = len(root.data) - root.start - 2 * (21 - root.coded)
    # As in dts_ace_budget.curve_bounds, subtract a conservative 1/4
    # log unit for each neighbouring band's offset and width change.
    rises = [high[0] - low[1] - 256 for levels in root.primary for low, high in zip(levels, levels[1:])]
    if min(rises) <= 0 or any(root.adjustments):
        raise ValueError('expected rising RMS and zero explicit adjustments')
    floor = curve(root, target - (len(root.data) - 60) // 2)
    ceiling = curve(root, target)
    # Each band's base quota is monotone in the Q10 intercept.
    vectors = set()
    for t in range(8192):
        base = base_curve(t, root.parameter, 8)
        if all(floor[b] <= q <= ceiling[b] for b, q in enumerate(base)):
            vectors.add(tuple(base[4:]))
    other = [list(map(min, zip(*(v for q, v in choices.items() if q >= low))))
             for b, (choices, low) in enumerate(zip(options, floor + [0])) if not 4 <= b <= 7]
    gaps = []
    for j, available in enumerate(capacity):
        joint = min(sum(options[b][q][j] for b, q in enumerate(v, 4)) for v in vectors)
        tail = 2 * (21 - headers[165 + j].coded)
        gaps.append(joint + sum(v[j] for v in other) + tail - available)
    print(f'  AU 164 bands 4..7: {len(vectors)} joint quotas, minimum RMS rise {min(rises)} Q10')
    band5 = sorted({v[1] for v in vectors})
    later = sorted({options[5][q][182 - 165] for q in band5})
    print(f'  Band 5 quotas at AU 164: {intervals(band5)}, AU 182: {intervals(later)}')
    print(f'  AU 165..184 lower bounds on allocated minus available bits: {gaps}')
    adjacent_bounds(headers, tables, capacity, options, floor, ceiling)


def suffix(headers, capacity, options):
    # AU 165 drops the suffix, so its later quotas are independent of
    # AU 164. The preceding coded band's width also follows from the budget.
    start = headers[165].coded
    tail = []
    for choices in options[start:headers[184].coded]:
        quota, = {v[-1] for v in choices.values()}
        tail.append(quota)
    room = capacity[-1] - sum(tail) - 2 * (21 - headers[184].coded)
    limit = room - 2 * (start - 1)
    last, = {width(start - 1, q) for q in range(2, limit + 1)}
    widths = [0] * (start - 1) + [last] + [width(b, q) for b, q in enumerate(tail, start)]
    widths.extend([1] * (21 - headers[184].coded))
    # Retain every prefix length compatible with the relaxed budget.
    states = {(0, 0)}
    for b in range(start - 1):
        states = {(used + q, n + width(b, q)) for used, n in states
                  for q in range(2, room - used - 2 * (start - b - 1) + 1)}
    positions = sorted({len(headers[184].data) - capacity[-1] + 2 * n for _, n in states})
    print(f'  AU 184 bands {start}..{headers[184].coded - 1}: {tail}, prefix budget {room}, '
          f'band {start - 1} starts {positions}')
    return [{184: (widths, pos)} for pos in positions]


def refinement_paths(headers, capacity, options):
    """Joint refinement starts at AU 182..184, independent of the balance."""
    frames = range(182, 185)
    # An initial quota fixes a triple of widths for one band. Sum those
    # triples over the prefix without mixing different histories across AUs.
    prefix = headers[165].coded - 1
    starts = {tuple(len(headers[au].data) - cap for au, cap in zip(frames, capacity[-3:]))}
    suffixes = []
    for b, choices in enumerate(options):
        triples = {tuple(width(b, q) if b < headers[au].coded else 1
                         for au, q in zip(frames, v[-3:])) for v in choices.values()}
        if b < prefix:
            starts = {tuple(p + 2 * n for p, n in zip(start, triple))
                      for start in starts for triple in triples}
        else:
            suffixes.append(triples)
    # Only the last band before the dropped region still has more than
    # one width triple. All higher bands are rebuilt from zero reference.
    for suffix_widths in product(*suffixes):
        for start in starts:
            yield {au: ([0] * prefix + list(widths), pos)
                   for au, widths, pos in zip(frames, zip(*suffix_widths), start)}


def propagate_levels(headers, tables, frames, history, refinements, *, final_rms=True):
    # Table 9-46. Propagate the time predictor with +/- 1/2 refinement
    # uncertainty except where known first indices narrow the interval.
    offset, temporal, spectral, _ = tables
    low, high = (row.copy() for row in history)
    for au in frames:
        if au in refinements:
            widths, pos = refinements[au]
            bits = Bits(headers[au].data, pos)
        frequency = [0, 0]
        previous = [0, 0]
        for i, symbol in enumerate(headers[au].symbols):
            b, ch = divmod(i, 2)
            frequency[ch] += previous[ch] * spectral[b]
            previous[ch] = (symbol + 1) // 2 if symbol & 1 else -(symbol // 2)
            value = frequency[ch] + 1024 * previous[ch]
            for bound in (low, high):
                bound[i] = value + max(-16384, bound[i]) * temporal[b] // 1024
            if final_rms and au == frames[-1]:
                low[i] += offset[b]
                high[i] += offset[b]
            else:
                # Table 9-74. Each known first index confines
                # all possible late corrections to its subinterval.
                n = widths[b] if au in refinements else 0
                index = bits.read(n) if n else 0
                low[i] += (index << (10 - n)) - 512
                high[i] += ((index + 1) << (10 - n)) - 512
    return low, high


def equal_prefix(headers, capacity, options, band):
    """Project the equal-index hypothesis onto one AU 164 quota, allowing negative balances."""
    chain = [headers[au] for au in range(165, 170)]
    if not all(h.equal_residuals for h in chain):
        raise ValueError('expected matching primary symbols')
    bodies = [h.data[-cap:] for h, cap in zip(chain, capacity)]
    # A dropped band has zero reference and one refinement bit per channel.
    # Prefixes with the same five end positions have identical continuations.
    paths = {(0,) * len(chain): set()}
    for b, choices in enumerate(options):
        widths = {}
        for q, values in choices.items():
            key = tuple(width(b, v) if v else 1 for v in values[:len(chain)])
            widths.setdefault(key, set()).add(q)
        extended = {}
        for positions, prior in paths.items():
            for sizes, candidates in widths.items():
                if any(i + 2*n > len(data) or data[i:i+n] != data[i+n:i+2*n]
                       for data, i, n in zip(bodies, positions, sizes)):
                    continue
                ends = tuple(i + 2*n for i, n in zip(positions, sizes))
                extended.setdefault(ends, set()).update(candidates if b == band else prior)
        paths = extended
    return sorted(set().union(*paths.values()))


def adjacent_bounds(headers, tables, capacity, options, floor, ceiling):
    """Bound unit-gain excess above any reference between the two neighbours."""
    # The model-1 headers fix the first indices. Enclose all late bits
    # and all AU 163 refinement choices before predicting AU 164.
    refinements = {}
    for au, (_, quotas, _) in enumerate(control(headers, 161, 162, 1), 161):
        widths = [width(b, q) for b, q in enumerate(quotas)] + [1] * (21 - len(quotas))
        refinements[au] = widths, headers[au].start
    initial = [[x] * 42 for x in (-21 * 32 * 1024, 21 * 32 * 1024)]
    low, high = propagate_levels(headers, tables, range(94, 165), initial, refinements)

    # Pool across channels, taking even the loudest possible centre
    # against the quietest possible adjacent band. Capping only lowers it.
    b = 7
    peak = max(high[2*b:2*b+2])
    neighbour = min(*low[2*b-2:2*b], *low[2*b+2:2*b+4])
    extra = max(0, peak - neighbour) * 2 * WIDTH[b] // 1024
    j = 182 - 165
    room = capacity[j] - 2 * (21 - headers[182].coded)
    other = sum(min(v[j] for q, v in choices.items() if q >= bound)
                for k, (choices, bound) in enumerate(zip(options, floor + [0])) if k != b)
    valid = min(q for q, v in options[b].items() if q >= floor[b] and v[j] + other <= room)
    best = min(v[j] for q, v in options[b].items() if floor[b] <= q <= ceiling[b] + extra)
    print(f'  AU 164 band {b}: cross-channel adjacent RMS gap <= {peak-neighbour} Q10, '
          f'quota <= {ceiling[b]} + {extra}, AU 182 deficit >= {other + best - room}')
    print(f'  Nonnegative AU 182 balance requires AU 164 band {b} quota >= {valid}')
    print(f'  Equal L/R first indices in AU 165..169 alone allow AU 164 band {b} quotas '
          f'{intervals(equal_prefix(headers, capacity, options, b))}')


def adjustment_bound(headers, tables, history, refinements):
    low, high = propagate_levels(headers, tables, range(182, 186), history, refinements)
    result = []
    for b in range(headers[185].coded):
        neighbours = [j for j in (b - 1, b + 1) if 0 <= j < 21]
        excess = max(high[2*b + ch] - max(low[2*j + ch] for j in neighbours) for ch in range(2))
        peak = min(MAXIMUM[b], max(0, excess) * 2 * WIDTH[b] // 1024)
        # Model 2 subtracts one step only when the estimate exceeds it.
        # The stream cap can only reduce the estimate before this step.
        quantum = step(b, 2)
        result.append(max(min(peak, quantum), peak - quantum))
    return result


def first_codes(data, quota):
    n = width(0, quota)
    return data[:n], data[n:2*n]


def successor_map(successor):
    # Check that every reference gives the same end for every code.
    pos = successor.start
    predicted = []
    for b in range(successor.coded):
        choices, ends = {}, set()
        for q in range(2, MAXIMUM[b] + 1):
            bits = Bits(successor.data, pos)
            choices[q] = differential(bits, b, q, successor.k)
            ends.add(bits.position)
        pos, = ends
        predicted.append(choices)
    return predicted, pos


def deficit_bounds(base, target, predicted, room, minimum, bounds):
    upper = list(map(max, zip(*bounds)))
    # The trial t=2048 fits and every band already exceeds its VQ floor.
    trial = base(2048)
    if sum(trial) + sum(upper) > target or any(q < m for q, m in zip(trial, minimum)):
        raise ValueError('lower trial needs a different budget or VQ floor')
    split = len(predicted)
    high_cap = max(sum(row[split:]) for row in bounds)
    # Two independent bounds on AU 186 spending for each AU 185 intercept.
    # One sums the smallest possible predicted quotas. The other uses
    # the fact that the next intercept must overshoot the AU 185 target.
    deficits = {}
    for t in range(2048, 8192):
        current = base(t)
        if sum(map(min, current, MAXIMUM)) > target:
            break
        least = reduction = 0
        for choices, lo, extra in zip(predicted, current, upper):
            domain = range(lo, min(lo + extra, max(choices)) + 1)
            least += min(choices[q] for q in domain)
            reduction += max(q - choices[q] for q in domain)
        following = base(t + 1)
        jump = sum(following[:split]) - sum(current[:split])
        low_needed = target + 1 - jump - sum(following[split:]) - high_cap
        deficits[t] = max(least, low_needed - reduction) - room
    print(f'  AU 182..184: {len(bounds)} refinement paths, high-band adjustment <= {high_cap}')
    print(f'  AU 186 allocated minus available >= {min(deficits.values())} bits')
    return deficits


def check_pair(headers, tables, capacity, options):
    h, successor = headers[185], headers[186]
    if (h.model, successor.model) != (2, 4):
        raise ValueError('unexpected model-2 control fields')
    target = len(h.data) - h.start - 2 * (21 - h.coded)
    predicted, pos = successor_map(successor)
    split = successor.coded
    room = len(successor.data) - pos - 2 * (21 - split)

    def base(t):
        return [x + a for x, a in zip(base_curve(t, h.parameter, h.coded), h.adjustments)]

    # Every sync residual has magnitude <= 32 and all frequency weights
    # are at most one. AU 93..181 is common to all refinement paths.
    initial = [[x] * 42 for x in (-21 * 32 * 1024, 21 * 32 * 1024)]
    history = propagate_levels(headers, tables, range(94, 182), initial, {}, final_rms=False)
    bounds = [adjustment_bound(headers, tables, history, path)
              for path in refinement_paths(headers, capacity, options)]
    deficits = deficit_bounds(base, target, predicted, room, tables[3], bounds)

    print('  Additional assumption: equal first L/R codes at band 0 in AU 185/186')
    valid = []
    for q, after in predicted[0].items():
        left, right = first_codes(h.data[h.start:], q)
        next_left, next_right = first_codes(successor.data[pos:], after)
        if left == right and next_left == next_right:
            valid.append(q)
    # Band zero has no slope term. Invert the rounded-down base quota.
    last = ((max(valid) - h.adjustments[0] + 1) * 1024 - 1) // (2 * WIDTH[0])
    print(f'  AU 186 first refinement at {pos}, AU 185 band 0 quotas {intervals(valid)}, intercept <= {last}')
    print(f'  AU 186 allocated minus available >= {min(d for t, d in deficits.items() if t <= last)} bits')

    print('  Further assumption: nonnegative AU 184/186 balances')
    bounds = [adjustment_bound(headers, tables, history, path) for path in suffix(headers, capacity, options)]
    upper = list(map(max, zip(*bounds)))
    # Bound the low bands by reversing the actual AU 186 deltas.
    limits = [x + y for x, y in zip(base(last), upper)]
    for b, choices in enumerate(predicted):
        room += max(q - after for q, after in choices.items() if q <= limits[b])
    # At the next Q10 intercept the cost must exceed the target.
    jump = max(sum(base(t+1)[:split]) - sum(base(t)[:split]) for t in range(2048, last + 1))
    high = sum(base(last + 1)[split:])
    required = target + 1 - room - jump - high
    possible = max(sum(row[split:]) for row in bounds)
    print(f'  AU 185 budget {target}, low bands <= {room}, next step <= {jump}, '
          f'high bands before masking <= {high}')
    print(f'  bands {split}..{h.coded - 1} need >= {required} additional bits, local peaks supply <= {possible}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams built with DTS-UHD ACE')
    parser.add_argument('--androidx', type=Path, required=True, help='demuxed AndroidX DTS-UHD sample')
    parser.add_argument('--pdf', type=Path, required=True, help=PIN['standard'])
    args = parser.parse_args()
    data = read_androidx(args.androidx)
    packets = inspect(args.tool, data)
    tables = prediction_tables(ace_tables(args.pdf))
    pairs = {i: stream_headers(packets, data, i) for i in range(1, 5)}
    print('Assumptions: unary21, per-bin-tail, local-peak adjustment estimates')
    # The other two pairs start at model 1. Their actual first codes
    # can be read directly, without any assumption on masking or symmetry.
    for index in (1, 3):
        for au, (body, quotas, _) in enumerate(control(pairs[index], 185, 186, 1), 185):
            left, right = first_codes(body, quotas[0])
            print(f'Control pair {index} AU {au} band 0 quota {quotas[0]}, L/R {left}/{right}')
    for index, headers in pairs.items():
        print(f'Stereo pair {index} (one-based)')
        capacity, options = trajectories(headers, 164, 184)
        model_zero(headers, tables, capacity, options)
        if headers[185].model == 2:
            check_pair(headers, tables, capacity, options)
