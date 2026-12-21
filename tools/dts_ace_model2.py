#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check OOA's local-peak masking rule against the AndroidX model-2 streams.

Assume unary21, per-bin-tail, nonnegative initial balances at AU 184
and 186, and matching left/right first indices in band zero at AU 185
and 186. Only the packet boundaries come from ooa_streams.
"""
import argparse
from pathlib import Path
import subprocess

from dts_ace_budget import (Bits, MAXIMUM, WIDTH, base_curve, differential, inspect,
                            intervals, read_androidx, step, stream_headers, trajectories)
from dts_ace_refinement import control, width
from extract_dts_ace import PIN, checked, rows


def coefficients(pdf):
    source = checked(pdf.read_bytes(), PIN['pdf_sha256'], pdf)
    text = subprocess.check_output(['pdftotext', '-layout', '-enc', 'UTF-8', '-', '-'], input=source)
    text = text.decode('utf-8')

    def table(number, sizes):
        body = text.rsplit(f'Table 10-{number}:', 1)[1].split('Table 10-', 1)[0]
        return rows(body, number, sizes)

    bands = table(4, [23] + [22] * 6)
    offset = [round(1024 * float(x) - 512 * float(y)) for x, y in zip(bands[3], bands[2])]
    temporal, spectral = ([round(1024 * float(x)) for x in table(n, [22, 22])[0]] for n in (9, 10))
    return offset, temporal, spectral, list(map(int, bands[5]))


def suffix(headers):
    # AU 165 drops the suffix, so its later quotas are independent of
    # AU 164. The preceding coded band's width also follows from the budget.
    capacity, options = trajectories(headers, 164, 184)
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
    return widths, positions


def adjustment_bound(headers, tables, widths, pos):
    # Table 9-46. Bound all sync contributions, then propagate the
    # time predictor with the entire +/- 1/2 refinement interval.
    offset, temporal, spectral, _ = tables
    low, high = [[x] * 42 for x in (-21 * 32 * 1024, 21 * 32 * 1024)]
    bits = Bits(headers[184].data, pos)
    for au in range(94, 186):
        frequency = [0, 0]
        previous = [0, 0]
        for i, symbol in enumerate(headers[au].symbols):
            b, ch = divmod(i, 2)
            frequency[ch] += previous[ch] * spectral[b]
            previous[ch] = (symbol + 1) // 2 if symbol & 1 else -(symbol // 2)
            value = frequency[ch] + 1024 * previous[ch]
            for bound in (low, high):
                bound[i] = value + max(-16384, bound[i]) * temporal[b] // 1024
            if au == 185:
                low[i] += offset[b]
                high[i] += offset[b]
            else:
                # Table 9-74. At AU 184 the known first index confines
                # all possible late corrections to its subinterval.
                n = widths[b] if au == 184 else 0
                index = bits.read(n)
                low[i] += (index << (10 - n)) - 512
                high[i] += ((index + 1) << (10 - n)) - 512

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


def check_pair(headers, tables):
    h, successor = headers[185], headers[186]
    if (h.model, successor.model) != (2, 4) or not (h.equal_residuals and successor.equal_residuals):
        raise ValueError('unexpected model-2 control fields')
    widths, positions = suffix(headers)
    bounds = [adjustment_bound(headers, tables, widths, pos) for pos in positions]
    upper = list(map(max, zip(*bounds)))
    target = len(h.data) - h.start - 2 * (21 - h.coded)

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

    valid = []
    for q, after in predicted[0].items():
        left, right = first_codes(h.data[h.start:], q)
        next_left, next_right = first_codes(successor.data[pos:], after)
        if left == right and next_left == next_right:
            valid.append(q)
    # Band zero has no slope term. Invert the rounded-down base quota.
    last = ((max(valid) - h.adjustments[0] + 1) * 1024 - 1) // (2 * WIDTH[0])
    print(f'  AU 186 first refinement at {pos}, AU 185 band 0 quotas {intervals(valid)}, intercept <= {last}')

    def base(t):
        return [x + a for x, a in zip(base_curve(t, h.parameter, h.coded), h.adjustments)]

    # The trial t=2048 fits and every band already exceeds its VQ floor.
    trial = base(2048)
    if sum(trial) + sum(upper) > target or any(q < m for q, m in zip(trial, tables[3])):
        raise ValueError('lower trial needs a different budget or VQ floor')
    split = successor.coded
    room = len(successor.data) - pos - 2 * (21 - split)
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
    tables = coefficients(args.pdf)
    print('Assumptions: unary21, per-bin-tail, nonnegative AU 184/186 balances, '
          'equal L/R first indices in band 0 at AU 185/186')
    # The other two pairs start at model 1. Their actual first codes
    # can be read directly, without any assumption on masking or symmetry.
    for index in (1, 3):
        headers = stream_headers(packets, data, index)
        for au, (body, quotas, _) in enumerate(control(headers, 185, 186, 1), 185):
            left, right = first_codes(body, quotas[0])
            print(f'Control pair {index} AU {au} band 0 quota {quotas[0]}, L/R {left}/{right}')
    for index in (2, 4):
        print(f'Stereo pair {index} (one-based)')
        check_pair(stream_headers(packets, data, index), tables)
