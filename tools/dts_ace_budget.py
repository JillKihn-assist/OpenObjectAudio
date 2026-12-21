#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Bound model-0 quotas from the AndroidX ACE sample's first stereo stream.

The stream tool supplies packet lengths. The bit reader below independently
follows unary21 and the differential codes in two uninterrupted model-4 runs.
All bounds assume a nonnegative balance before spectral reconstruction.
"""
import argparse
from dataclasses import dataclass
from itertools import groupby
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from dts_ace import inspect, read_androidx
from extract_dts_ace import PIN, checked, rows


# TS 103 491 Tables 9-38, 9-58 and 10-4. Only the first 21 bands at
# 48 kHz occur here. All channels are active in every selected AU.
WIDTH = [8]*8 + [16]*3 + [32]*4 + [48]*2 + [80, 96, 160, 176]
MONO_MAXIMUM = [68]*8 + [136]*3 + [272]*4 + [384]*2 + [592, 608, 608, 640]
MAXIMUM = [2 * limit + width for limit, width in zip(MONO_MAXIMUM, WIDTH)]
GUARANTEED = 2


def ace_tables(pdf):
    source = checked(pdf.read_bytes(), PIN['pdf_sha256'], pdf)
    text = subprocess.check_output(['pdftotext', '-layout', '-enc', 'UTF-8', '-', '-'], input=source)
    text = text.decode('utf-8')

    def table(number, sizes):
        body = text.rsplit(f'Table 10-{number}:', 1)[1].split('Table 10-', 1)[0]
        return rows(body, number, sizes)

    return table


def prediction_tables(table):
    bands = table(4, [23] + [22] * 6)
    offset = [round(1024 * float(x) - 512 * float(y)) for x, y in zip(bands[3], bands[2])]
    temporal, spectral = ([round(1024 * float(x)) for x in table(n, [22, 22])[0]] for n in (9, 10))
    return offset, temporal, spectral, list(map(int, bands[5]))


def centered(alpha, pivot, code):
    if 2 * pivot >= alpha:
        return alpha - 1 - centered(alpha, alpha - 1 - pivot, code)
    if code > 2 * pivot:
        return code
    return pivot + (code + 1) // 2 if code & 1 else pivot - code // 2


class InvalidGolomb(ValueError):
    """The reference quota would put this symbol outside the alphabet."""


class Bits:
    """MSB-first syntax in TS 103 491 §8.2."""

    def __init__(self, data, position=0):
        self.data = data
        self.position = position

    def read(self, n=1):
        start = self.position
        self.position += n
        if self.position > len(self.data):
            raise ValueError('truncated ACE stream')
        return int(self.data[start:self.position] or '0', 2)

    def unary(self, alpha):
        for value in range(alpha - 1):
            if self.read():
                return value
        return alpha - 1

    def uniform(self, alpha):
        if alpha == 1:
            return 0
        width = (alpha - 1).bit_length()
        gap = (1 << width) - alpha
        prefix = self.read(width - 1)
        return prefix if prefix < gap else 2 * prefix + self.read() - gap

    def golomb(self, alpha, k):
        if k >= (alpha - 1).bit_length() - 1:
            return self.uniform(alpha)
        code = self.read(k) + (self.unary(1 + ((alpha - 1) >> k)) << k)
        if code >= alpha:
            raise InvalidGolomb('Golomb code exceeds the reference alphabet')
        return code

    def limited(self, alpha, k, limit):
        limit = min(alpha - 1, max(limit, 1 << k))
        code = self.golomb(limit + 1, k)
        return code if code < limit else limit + self.uniform(alpha - limit)

    def count(self, previous):
        if previous is None:
            return self.uniform(22)
        code = self.limited(22, 0, 7)
        diff = -((code + 1) // 2) if code & 1 else code // 2
        return (previous + diff) % 22


@dataclass
class Header:
    data: str
    lts: bool
    highres: bool
    coded: int
    ms_mono: int
    model: int
    parameter: int
    k: int
    start: int           # First differential code or end of unsigned adjustments.
    adjustments: list    # Explicit adjustments per band in bits.
    primary: list        # Q10 intervals before refinement and band offsets.
    symbols: list        # Primary Rice symbols in band/channel order.
    equal_residuals: bool
    first_mid_side: bool
    all_mid_side: bool
    short: bool


def primary_ranges(symbols, prev, channels):
    """Enclose each channel's primary lognorms for bands 4..8."""
    # At sync the time predictor is zero. The first nine signed residuals
    # have magnitudes <= 32 and every frequency weight is at most one.
    if not prev:
        extent = 9 * 32 * 1024
        return [[(-extent, extent)] * 5 for _ in range(channels)]
    # Table 9-46 with accumulated frequency residuals. Table 10-10's
    # first eight predictive multipliers after band zero, expressed in Q10.
    weights = (1024, 768, 512, 512, 461, 410, 410, 358)
    result = []
    for ch in range(channels):
        residual = [(x + 1) // 2 if x & 1 else -(x // 2) for x in symbols[ch::channels]]
        bounds = []
        for b, (low, high) in enumerate(prev.primary[ch], start=4):
            frequency = sum(x * w for x, w in zip(residual[:b], weights))
            value = 1024 * residual[b] + frequency
            # Tables 9-74 and 10-9. Allow either extreme of the combined
            # refinement, then enclose the time coefficient by band group.
            low = max(-16 * 1024, low - 512)
            high = max(-16 * 1024, high + 512)
            upper = 553 if b <= 5 else 538
            bounds.append((value + min(low * 512, low * upper) // 1024,
                           value + max(high * 512, high * upper) // 1024))
        result.append(bounds)
    return result


def read_header(payload, prev, channels):
    maximum = MONO_MAXIMUM if channels == 1 else MAXIMUM
    bits = Bits(''.join(f'{byte:08b}' for byte in payload))
    if bits.unary(4) != 0:
        raise ValueError('expected full coding')
    lts = bits.read()
    if lts:
        if prev and prev.lts:
            bits.limited(1020, 4, 127)
            if not bits.read():  # The sample uses a set bit for coefficient reuse.
                bits.uniform(29)
        else:
            bits.uniform(1020)
            bits.uniform(29)
    highres = len(bits.data) >= 1360 * channels and bool(bits.read())
    short = bits.read()
    bits.read(1 + short)

    # Tables 9-46..47 and 10-8.
    boost = bits.unary(6)
    symbols = []
    for band in range(21):
        k = int(band == 0) if prev else max(0, 2 - band)
        if not prev and short:
            k = 3 if band == 0 else 0
        for _ in range(channels):
            symbols.append(bits.limited(64, k + boost, 31 if k else 15))
    if bits.read():
        read_change = bits.uniform if bits.unary(4) & 1 else bits.unary
        for band in range(1 + bits.uniform(21)):
            read_change(4 if band < 8 else 5)
    bits.read(2)

    coded = 21 - bits.count(21 - prev.coded if prev else None)
    ms_mono = bits.count(prev.ms_mono if prev else None) if channels == 2 else 0
    split = 21 - ms_mono if channels == 2 else 0
    modes = []
    if split:
        modes = [bits.read()] * split if bits.read() else [bits.read() for _ in range(split)]
        if 0 in modes and not bits.read():
            for region in (modes[:4], modes[4:12], modes[12:]):
                if 0 in region and bits.read():
                    bits.read(2)

    model = bits.uniform(6)
    parameter, k, adjustments = 10, 0, [0] * 21
    if model == 4:
        # The sum of the two rounded-up step counts can exceed the
        # rounded-up full range by at most one. Check k's alphabet first.
        low = max(ceil_steps(maximum[b] - channels, step(b, channels)) for b in range(coded))
        if low.bit_length() != (low + 1).bit_length():
            raise ValueError('reference-dependent Golomb parameter alphabet')
        k = bits.unary(low.bit_length())
    elif model in (0, 1, 2):
        parameter = centered(21, prev.parameter, bits.unary(21)) if prev else bits.unary(11)
        length = bits.uniform(22) if model else (0 if bits.read() else bits.uniform(21) + 1)
        for band in range(length):
            quantum = step(band, channels)
            limit = ceil_steps(maximum[band], quantum)
            adjustments[band] = quantum * bits.unary(limit + 1)
    else:
        raise ValueError(f'unexpected allocation model {model}')
    return Header(bits.data, lts, highres, coded, ms_mono, model, parameter, k, bits.position,
                  adjustments, primary_ranges(symbols, prev, channels), symbols,
                  channels == 2 and symbols[::2] == symbols[1::2],
                  bool(modes and modes[0]), channels == 2 and all(modes), bool(short))


def stream_headers(rows, data, index):
    channels = 1 if index == 0 else 2
    sync = [i for i, row in enumerate(rows) if row['sync']]
    if sync != [0, 93, 187]:
        raise ValueError('unexpected AndroidX sync points')
    result = {}
    for au in range(sync[1], len(rows)):
        row = rows[au]
        streams = row['streams']
        stream = streams[index]
        if (row['sample_rate'], stream['channels'], stream['bands']) != (48000, channels, 21):
            raise ValueError(f'unexpected stream geometry at AU {au}')
        end = row['offset'] + row['bytes'] - row['padding_bytes']
        start = end - sum(s['bytes'] for s in streams[index:])
        prev = None if row['sync'] else result[au - 1]
        result[au] = read_header(data[start:start + stream['bytes']], prev, channels)
    return result


def step(band, channels):
    return max(6, WIDTH[band] * channels // 8)


def ceil_steps(amount, quantum):
    return (amount + quantum - 1) // quantum


def differential(bits, band, quota, k, channels=2):
    maximum = (MONO_MAXIMUM if channels == 1 else MAXIMUM)[band]
    quantum = step(band, channels)
    ref = max(0, quota - channels)
    pivot = ceil_steps(ref, quantum)
    alpha = pivot + 1 + ceil_steps(maximum - channels - ref, quantum)
    delta = centered(alpha, pivot, bits.golomb(alpha, k)) - pivot
    return min(maximum, channels + max(0, ref + quantum * delta))


def propagate(chain, starts, band, quota, channels=2):
    # Tables 9-65..68. A dropped band loses its reference on re-entry.
    quotas, ends = [], []
    for row, pos in zip(chain, starts):
        if band >= row.coded:
            quota = 0
        else:
            bits = Bits(row.data, pos)
            quota = differential(bits, band, quota, row.k, channels)
            pos = bits.position
        quotas.append(quota)
        ends.append(pos)
    return quotas, tuple(ends)


def trajectories(headers, origin, last):
    root = headers[origin]
    chain = [headers[i] for i in range(origin + 1, last + 1)]
    if root.model != 0 or root.coded != 20 or any(row.model != 4 for row in chain):
        raise ValueError(f'unexpected prediction chain at AU {origin}')
    offsets = tuple(row.start for row in chain)
    options = []
    for b, limit in enumerate(MAXIMUM):
        choices = range(GUARANTEED, limit + 1) if b < root.coded else [0]
        vectors, ends = {}, set()
        for quota in choices:
            vectors[quota], positions = propagate(chain, offsets, b, quota)
            ends.add(positions)
        # Only a common end position lets us vary the next band independently.
        if len(ends) != 1:
            raise ValueError(f'AU {origin} band {b} shifts the next differential code')
        offsets = ends.pop()
        options.append(vectors)
    count = sum(map(len, options[:root.coded]))
    print(f'AU {origin}..{last}, parameter {root.parameter}, {sum(root.adjustments)} explicit adjustment bits, '
          f'{count} candidate quotas, all code boundaries invariant')
    capacity = [len(row.data) - end for row, end in zip(chain, offsets)]
    return capacity, options


def intervals(values):
    out = []
    for _, run in groupby(enumerate(values), lambda item: item[1] - item[0]):
        seq = list(run)
        low, high = seq[0][1], seq[-1][1]
        out.append(str(low) if low == high else f'{low}..{high}')
    return ', '.join(out)


def bounds(origin, capacity, options, first, last, bands, floor):
    def cost(values):
        return sum(values[first - origin - 1:last - origin])

    # Minima may occur at incompatible root allocations. Their sum remains
    # a lower bound even with the intercept and adjustment cap relaxed.
    minima = [min(map(cost, choices.values())) for choices in options]
    margin = cost(capacity) - sum(minima)
    print(f'  AU {first}..{last}: {cost(capacity)} bits left, independent minima {sum(minima)}')
    for b in bands:
        limit = minima[b] + margin
        valid = [q for q, vector in options[b].items() if q >= floor[b] and cost(vector) <= limit]
        print(f'  band {b}: at most {limit} bits over the window, AU {origin} quota {intervals(valid)}')


def base_curve(intercept, parameter, coded=20, channels=2):
    # Table 9-62. The high-band correction starts at index 20.
    return [channels * width * max(0, intercept - b * (82 + 8 * parameter) - 1024 * (b > 19)) // 1024
            for b, width in enumerate(WIDTH[:coded])]


def curve_bounds(root):
    if any(root.adjustments):
        raise ValueError('expected a curve with no explicit adjustments')
    budget = len(root.data) - root.start
    cap = (len(root.data) - 60) // 2
    # Every 48 kHz VQ minimum through band 19 is at most 28. At the two
    # intercepts checked here even the smallest raw quota reaches that bound.
    def upper(parameter, target):
        for t in range(1, 8193):
            if sum(base_curve(t, parameter)) > target:
                return t - 1
        raise ValueError('budget exceeds the search range')

    lo = upper(root.parameter, budget - cap)
    hi = upper(root.parameter, budget)
    small = base_curve(lo, root.parameter)
    large = base_curve(hi, root.parameter)
    ceilings = []
    for p in range(21):
        curve = base_curve(upper(p, budget), p)
        if min(curve) < 28 or any(x >= limit for x, limit in zip(curve, MAXIMUM)):
            raise ValueError('zero-adjustment upper bound needs VQ clipping')
        ceilings.append(curve)
    if min(small) < 28:
        raise ValueError('lower bound needs VQ clipping')
    print(f'  {budget} available bits, cap {cap}, Q10 intercept {lo}..{hi}')
    print(f'  bands 5..7 before masking {small[5:8]}..{large[5:8]}, '
          f'maxima over 21 slopes {[max(q[b] for q in ceilings) for b in (5, 6, 7)]}')
    # Table 10-4: offset - 0.5*log2(width) falls by at most 1/4 per
    # adjacent pair in bands 4..8. A positive gap excludes a local peak.
    for channel, levels in enumerate(root.primary):
        gaps = [right[0] - left[1] - 256 for left, right in zip(levels, levels[1:])]
        print(f'  channel {channel}, Q10 lower bounds on log RMS rises from band 4 to 8: {gaps}')
    return small


def ambiguity(root, capacity, options):
    # Two constructive witnesses for AU 164, differing by a one-bit transfer.
    # Check that each is a valid allocation at the largest affordable intercept.
    budget = len(root.data) - root.start
    solutions = []
    for head in ([25, 0, 0, 7, 0, 26, 25, 43, 84], [24, 0, 0, 8, 0, 26, 25, 43, 84]):
        extra = head + [0] * (root.coded - len(head))
        if sum(extra) > (len(root.data) - 60) // 2:
            raise ValueError('witness exceeds the adjustment cap')
        for t in reversed(range(8192)):
            raw = [x + y for x, y in zip(base_curve(t, root.parameter), extra)]
            if sum(min(x, limit) for x, limit in zip(raw, MAXIMUM)) <= budget:
                break
        if min(raw) < 28 or sum(raw) != budget or any(x > limit for x, limit in zip(raw, MAXIMUM)):
            raise ValueError('witness requires clipping or misses the target')
        vectors = list(zip(*(choices[q] for choices, q in zip(options, raw + [0]))))
        margins = [left - sum(vector) for left, vector in zip(capacity, vectors)]
        print(f'  adjustments {head}, Q10 {t}, AU 164 bands 0..3 {raw[:4]}, AU 165 {vectors[0][:4]}')
        solutions.append((vectors, margins))
    (first, margins), (second, other) = solutions
    if first == second or margins != other or min(margins) < 0:
        raise ValueError('the two allocations need distinct vectors and equal nonnegative balances')
    print(f'  identical AU 165..184 balances {margins}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams built with DTS-UHD ACE')
    parser.add_argument('--androidx', type=Path, required=True, help='demuxed AndroidX DTS-UHD sample')
    args = parser.parse_args()
    data = read_androidx(args.androidx)
    headers = stream_headers(inspect(args.tool, data), data, 1)
    capacity, options = trajectories(headers, 138, 160)
    bounds(138, capacity, options, 140, 155, [17], [GUARANTEED] * 20)
    capacity, options = trajectories(headers, 164, 184)
    floor = curve_bounds(headers[164])
    bounds(164, capacity, options, 182, 182, [5, 6, 7], floor)
    ambiguity(headers[164], capacity, options)


if __name__ == '__main__':
    main()
