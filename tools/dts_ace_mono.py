#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Project the AndroidX mono history onto the AU 165/166 Golomb alphabets.

Compare OOA's peak and envelope estimates with unary21, per-bin-tail
and low-resolution VQ. Only byte boundaries come from the stream tool.
The sign of the balance after model-4 prediction is unconstrained.
"""
import argparse
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from itertools import product
from math import comb, hypot, log2
from pathlib import Path

from dts_ace_budget import (Bits, InvalidGolomb, MONO_MAXIMUM, WIDTH, ace_tables,
                            base_curve, centered, differential, inspect, intervals,
                            prediction_tables, propagate, read_androidx, stream_headers)
from dts_ace_refinement import width
from extract_dts_ace import PIN


class ShapeReader:
    """Count vector bits and optionally recover normalized pulse directions."""
    low_bits = (10, 17, 23, 29, 35)

    def __init__(self, table, *, component=False, centered=False):
        def integers(n, sizes):
            return [list(map(int, row)) for row in table(n, sizes)]

        self.component = component or centered
        self.centered = centered
        self.max_bits, = integers(16, [207])
        if self.component:
            self.max_bits[:len(self.low_bits)] = self.low_bits
        self.max_k, = integers(17, [208])
        self.coefficients = integers(18, [2] * 207)
        self.beta = integers(19, range(2, 130))

    def log_ratio(self, level, index):
        # Table 10-19: signed Q11 log ratio, mirrored at equal energies.
        beta = self.beta[level // 2 - 1][min(index, level - index)]
        return -beta if 2 * index > level else beta

    @staticmethod
    def unit(values):
        length = hypot(*values)
        return [x / length for x in values] if length else values

    def split(self, bits, size, log_q4, budget, single=False, *, reorder=False):
        # Table 9-95 uses the complete vector width to quantize the angle.
        e = min(16 * budget // (size - 1) + log_q4 // 2 - 16, 16 * (budget - 2))
        level = 1
        if not single and e >= 8:
            whole, frac = divmod(min(e, 128), 16)
            level = ((round(512 * 2**(frac / 16)) >> (9 - whole)) + 1) & ~1
        start = bits.position
        index = bits.uniform(level + 1)
        if reorder:
            index = centered(level + 1, level // 2, index)
        available = budget - (bits.position - start)
        if index in (0, level):
            return (available, 0, index, level) if index else (0, available, index, level)
        beta = self.log_ratio(level, index)
        dimension = size // 2 if self.component else size
        delta = (1023 - (dimension - 1) * beta) // 2048
        left = max(0, min(available, (available + 1 - delta) // 2))
        return left, available - left, index, level

    def vector(self, bits, size, log_q4, budget, depth=0, *, reorder=False, direction=False):
        """Optional signed VQ direction before reconditioning, hole fill and reshaping."""
        remaining = len(bits.data) - bits.position
        budget = min(budget, remaining)
        if budget < 2:
            return [0.] * size if direction else None
        if depth <= 3 and size >= 4 and budget > self.max_bits[size - 2]:
            # Tables 9-92..95. Split the larger budget first, keeping
            # the longer half first in case of equal budgets.
            left, right, index, level = self.split(bits, size, log_q4, budget, reorder=reorder)
            half = size // 2
            if index in (0, level):
                active = self.vector(bits, size - half if index else half, log_q4 - 16, left + right,
                                     depth + 1, reorder=reorder, direction=direction)
                if direction:
                    empty = [0.] * (size - len(active))
                    return active + empty if index else empty + active
                return
            large, small = sorted(((left, size - half), (right, half)), reverse=True)
            start = bits.position
            a = self.vector(bits, large[1], log_q4 - 16, large[0], depth + 1,
                            reorder=reorder, direction=direction)
            share = max(0, large[0] - (bits.position - start) - 3)
            b = self.vector(bits, small[1], log_q4 - 16, small[0] + share, depth + 1,
                            reorder=reorder, direction=direction)
            if direction:
                if right > left:
                    a, b = b, a
                ratio = 2 ** (self.log_ratio(level, index) / 2048)
                # Restore the parent gain locally when one child has no pulses.
                return self.unit([ratio * v for v in a] + b)
            return

        # Table 9-107. Keep the pulse estimate in Q9 until rounding.
        limit = min(128, self.max_k[size - 1])
        cap = self.low_bits[size - 2] if size <= 6 else 32 + min(size, limit)
        whole, frac = divmod(min(budget, cap) * 512 // (size - 1), 512)
        a, b = self.coefficients[size - 2]
        scale = round(512 * 2**((frac // 4) / 128))
        pulses = max(1, min(limit, ((scale * b << whole) // 512 - a + 255) // 512))
        while (comb(pulses + size - 1, pulses) - 1).bit_length() + min(pulses, size) > remaining:
            pulses -= 1
        # Count nonempty coordinates by unranking weak compositions.
        rank = bits.uniform(comb(pulses + size - 1, pulses))
        if direction:
            values = [0.] * size
        for n in range(size, 0, -1):
            if not pulses:
                break
            before = pulses
            while pulses and rank < comb(pulses + n - 2, pulses - 1):
                pulses -= 1
            if pulses:
                rank -= comb(pulses + n - 2, pulses - 1)
            if pulses != before:
                negative = bits.read()
                if direction:
                    values[size - n] = pulses - before if negative else before - pulses
        if direction:
            return self.unit(values)

    def corrections(self, h, quotas):
        if h.highres:
            raise ValueError('expected low-resolution mono coding')
        widths = [width(b, q, channels=1) for b, q in enumerate(quotas)] + [1] * (21 - h.coded)
        bits = Bits(h.data, h.start)
        indices = [bits.read(n) for n in widths]
        balance = len(h.data) - h.start - sum(quotas) - (21 - h.coded)
        for b, quota in enumerate(quotas):
            distance = h.coded - b
            share = int(balance * 7 / 32) if distance > 4 else int(balance / distance)
            start = bits.position
            shape = quota - widths[b]
            self.vector(bits, WIDTH[b], round(16 * log2(WIDTH[b])), shape + share,
                        reorder=self.centered and not h.short)
            balance += shape - (bits.position - start)
        # Table 9-77. These payloads end in the first late pass.
        late = len(h.data) - bits.position
        for b in range(21):
            if bits.position < len(h.data) and widths[b] < 8:
                widths[b] += 1
                indices[b] = 2 * indices[b] + bits.read()
        if bits.position != len(h.data):
            raise ValueError('additional refinement pass needed')
        return [((2*x + 1) << (9 - n)) - 512 for x, n in zip(indices, widths)], late


def predict(h, history, tables):
    _, temporal, spectral, _ = tables
    frequency = previous = 0
    result = []
    for b, symbol in enumerate(h.symbols):
        frequency += previous * spectral[b]
        previous = (symbol + 1) // 2 if symbol & 1 else -(symbol // 2)
        base = frequency + 1024 * previous
        result.append(tuple(base + max(-16384, x) * temporal[b] // 1024 for x in history[b]))
    return result


def peak_bounds(h, levels, tables):
    offsets = tables[0]
    rms = [(a + x, z + x) for (a, z), x in zip(levels, offsets)]
    limits = []
    for b, (low, high) in enumerate(rms):
        left, right = zip(*(rms[k] for k in (b - 1, b + 1) if 0 <= k < len(rms)))
        limits.append(tuple(min(MONO_MAXIMUM[b], max(0, x * WIDTH[b] // 1024))
                            for x in (low - max(right), high - max(left))))
    if sum(x[1] for x in limits) > (len(h.data) - 60) // 2:
        raise ValueError('this history needs proportional capping')
    return limits[:h.coded]


def envelope_adjustments(h, levels, offsets):
    """Apply the closed-form decay to Q10 RMS levels using exact fractions."""
    extra = []
    envelope = max(0, levels[0][0] + offsets[0])
    for (level, _), offset, n, limit in zip(levels, offsets, WIDTH, MONO_MAXIMUM):
        x = max(0, level + offset)
        envelope = x + (envelope - x) * Fraction(5, 8)**(n // 8)
        extra.append(min(limit, max(0, (x - envelope) * n // 1024)))
    total = sum(extra)
    cap = (len(h.data) - 60) // 2
    if total > cap:
        extra = [v * cap // total for v in extra]
    return extra[:h.coded]


def quotas(h, minimum, adjustments, t):
    values = [min(limit, x + y + z) for x, y, z, limit in
              zip(base_curve(t, h.parameter, h.coded, channels=1), h.adjustments, adjustments, MONO_MAXIMUM)]
    active = False
    for b in reversed(range(h.coded)):
        active |= values[b] >= minimum[b]
        values[b] = max(minimum[b], values[b]) if active else 1
    return tuple(values)


def intercept(h, minimum, adjustments):
    target = len(h.data) - h.start - (21 - h.coded)
    lo, hi = 0, 8192
    while hi - lo > 1:
        mid = (lo + hi) // 2
        if sum(quotas(h, minimum, adjustments, mid)) > target:
            hi = mid
        else:
            lo = mid
    return lo


def refine(levels, corrections):
    return [(a + x, z + x) for (a, z), x in zip(levels, corrections)]


def enclose_refinements(h, levels, tables):
    # All possible first indices. Leave the late bits unconstrained.
    low, high = zip(*peak_bounds(h, levels, tables))
    minimum = tables[3]
    first = quotas(h, minimum, low, intercept(h, minimum, high))
    last = quotas(h, minimum, high, intercept(h, minimum, low))
    starts = {h.start}
    result = []
    for b, (a, z) in enumerate(levels):
        sizes = {width(b, q, channels=1) for q in range(first[b], last[b] + 1)}
        paths = [(p + n, n, Bits(h.data, p).read(n)) for p in starts for n in sizes]
        # The two extreme eight-bit bin centres lie 2 Q10 units inside
        # the interval boundaries, even when the first width is zero.
        lower = min((x << (10 - n)) - 510 for _, n, x in paths)
        upper = max(((x + 1) << (10 - n)) - 514 for _, n, x in paths)
        result.append((a + lower, z + upper))
        starts = {end for end, _, _ in paths}
    return result


def replay(headers, table, tables, reader, *, envelope=False, minimum_trial=None):
    """Follow the actual OOA rules separately from the interval projection."""
    sync_weights = [round(1024 * float(x)) for x in table(10, [22, 22])[1]]
    sync = (None, [0] * 21, sync_weights, None)
    history = [(0, 0)] * 21
    previous = ()
    balances = []
    for au in range(93, 185):
        h = headers[au]
        levels = predict(h, history, sync if au == 93 else tables)
        if h.model == 4:
            bits = Bits(h.data, h.start)
            current = []
            for b in range(h.coded):
                ref = previous[b] if b < len(previous) else 0
                start = bits.position
                try:
                    current.append(differential(bits, b, ref, h.k, channels=1))
                except InvalidGolomb:
                    if envelope:
                        raise
                    print(f'Replay stopped at AU {au} band {b} bit {start}, reference {ref}, '
                          f'invalid Golomb code {h.data[start:bits.position]}')
                    return
            h = replace(h, start=bits.position)
        else:
            if h.model == 1:
                extra = [0] * h.coded
            elif envelope:
                extra = envelope_adjustments(h, levels, tables[0])
            else:
                extra = [a for a, _ in peak_bounds(h, levels, tables)]
            t = intercept(h, tables[3], extra)
            current = quotas(h, tables[3], extra, t)
            if au == 164:
                rms = [a + x for (a, _), x in zip(levels, tables[0])]
                print(f'Replay AU {au}: Q10 log RMS bands 19/20 {rms[19:]}, '
                      f'adjustments {extra}, intercept {t}, quotas 9/10 {current[9:11]}')
            if au == 164 and minimum_trial is not None:
                # A sensitivity check only. Decode with the original quotas.
                cost = sum(quotas(h, tables[3], extra[:-1] + [0], minimum_trial))
                print(f'With bands 0..19 adjustments fixed, band 20 headroom at '
                      f'{minimum_trial}: {len(h.data) - h.start - cost} bits')
        if au >= 165:
            balances.append(len(h.data) - h.start - sum(current) - (21 - h.coded))
        corrections, _ = reader.corrections(h, current)
        history = refine(levels, corrections)
        previous = current
    print(f'Replay AU 165..184 initial balances {balances}')


def project(headers, tables, reader):
    minimum = tables[3]
    if [(headers[i].model, headers[i].coded) for i in range(161, 167)] != [
            (1, 20), (0, 21), (0, 20), (0, 21), (4, 11), (4, 12)]:
        raise ValueError('unexpected mono chain')
    # Sync residuals have magnitude <= 32. Propagate the full refinement
    # interval through AU 160, then start at the model-1 anchor.
    history = [(-21 * 32 * 1024, 21 * 32 * 1024)] * 21
    for au in range(94, 161):
        history = [(a - 510, z + 510) for a, z in predict(headers[au], history, tables)]
    h = headers[161]
    zero = [0] * h.coded
    t = intercept(h, minimum, zero)
    corrections, late = reader.corrections(h, quotas(h, minimum, zero, t))
    print(f'AU 161 model 1, intercept {t}, late bits {late}')
    history = refine(predict(h, history, tables), corrections)
    h = headers[162]
    history = enclose_refinements(h, predict(h, history, tables), tables)
    h = headers[163]
    levels = predict(h, history, tables)
    limits = peak_bounds(h, levels, tables)
    candidates = set()
    for extra in product(*(range(a, z + 1) for a, z in limits)):
        if any(x and y for x, y in zip(extra, extra[1:])):  # Adjacent mono peaks are exclusive.
            continue
        candidates.add(quotas(h, minimum, extra, intercept(h, minimum, extra)))

    root = headers[164]
    late_counts = Counter()
    trials = {}
    for q in candidates:
        corrections, late = reader.corrections(h, q)
        late_counts[late] += 1
        current = predict(root, refine(levels, corrections), tables)
        low, high = zip(*peak_bounds(root, current, tables))
        if any(high[9:11]):
            raise ValueError('bands 9 and 10 need separate adjustments')
        for t in range(intercept(root, minimum, high), intercept(root, minimum, low) + 1):
            # The largest last-band adjustment leaves the other bands
            # at their individual minima and consumes all available bits.
            base = base_curve(t, root.parameter, root.coded, channels=1)
            # A flat step costs the same under every fixed adjustment.
            # The search always takes the largest affordable intercept.
            if base == base_curve(t + 1, root.parameter, root.coded, channels=1):
                continue
            other = sum(quotas(root, minimum, low, t)[:-1])
            room = len(root.data) - root.start - other - base[-1]
            trials[t] = max(trials.get(t, 0), min(room, high[-1]))
    print(f'AU 163: {len(candidates)} quota vectors, late bits/counts {sorted(late_counts.items())}')

    chain = [headers[165], headers[166]]
    starts = tuple(h.start for h in chain)
    for b in range(9):
        starts, = {propagate(chain, starts, b, q, channels=1)[1] for q in range(1, MONO_MAXIMUM[b] + 1)}
    pairs = {t: tuple(base_curve(t, root.parameter, 11, channels=1)[9:]) for t in trials}
    legal = []
    for t, (a, b) in pairs.items():
        try:
            _, pos = propagate(chain, starts, 9, a, channels=1)
            propagate(chain, pos, 10, b, channels=1)
        except InvalidGolomb:
            continue
        legal.append(t)
    print(f'AU 164 Q10 intercepts {intervals(sorted(trials))}, band 9/10 pairs {sorted(set(pairs.values()))}')
    print(f'Necessary for legal AU 165/166 symbols: intercepts {intervals(sorted(legal))}, '
          f'pairs {sorted({pairs[t] for t in legal})}, band 20 adjustment <= {max(trials[t] for t in legal)}')
    return min(legal)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams built with DTS-UHD ACE')
    parser.add_argument('--androidx', type=Path, required=True)
    parser.add_argument('--pdf', type=Path, required=True, help=PIN['standard'])
    parser.add_argument('--partition', choices=('joint', 'component', 'centered'), default='joint',
                        help='vector split for the peak estimate, with a fixed centered envelope comparison')
    args = parser.parse_args()
    data = read_androidx(args.androidx)
    headers = stream_headers(inspect(args.tool, data), data, 0)
    table = ace_tables(args.pdf)
    tables = prediction_tables(table)
    reader = ShapeReader(table, component=args.partition == 'component', centered=args.partition == 'centered')
    print(f'Assumptions: unary21, per-bin-tail, {args.partition} partition, OOA local peaks and low-resolution VQ')
    minimum_trial = project(headers, tables, reader)
    replay(headers, table, tables, reader, minimum_trial=minimum_trial)
    print('Envelope estimate with centered partitions')
    replay(headers, table, tables, ShapeReader(table, centered=True), envelope=True)
