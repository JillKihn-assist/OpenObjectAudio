#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Author the MPEG-H FDP and HOA FDP vectors under tests/fixtures.

The encoder uses the checked-in 48 kHz spectral tables. The closed-loop
quantizer uses the integer FDP reference in tests/fixtures/mpegh_fdp.py with
the s1/s2 taps of a local libmpegh ia_core_coder_rom.c. The output holds
only authored spectra and payloads. With no output options both files are
regenerated. Supplying output paths writes only the requested files.
"""
import argparse
from pathlib import Path
import sys

from extract_mpegh_aac import Tables

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))

from fixtures.mpegh_fd import N, align  # noqa: E402
from fixtures import mpegh_oam as oam  # noqa: E402
from fixtures.mpegh_fdp import (BAND_20, BAND_21, LINES, Channel, Frame,  # noqa: E402
                                spacing, taps)


class Arithmetic:
    """Inverse of the half-open range decoder in src/mpegh/cpe.cpp (ISO/IEC 23003-3 §7.4)."""

    def __init__(self):
        self.low, self.high, self.follow, self.out = 0, 65536, 0, []

    def put(self, bit):
        self.out.append(str(bit))
        self.out.extend(str(1 - bit) * self.follow)
        self.follow = 0

    def encode(self, symbol, cdf):
        span = self.high - self.low
        floor = self.low + (cdf[symbol] * span >> 14)
        if symbol:
            self.high = self.low + (cdf[symbol - 1] * span >> 14)
        self.low = floor
        assert self.low < self.high, 'zero-width symbol'
        while True:
            if self.high <= 32768:
                self.put(0)
            elif self.low >= 32768:
                self.put(1)
                self.low -= 32768
                self.high -= 32768
            elif self.low >= 16384 and self.high <= 49152:
                self.follow += 1
                self.low -= 16384
                self.high -= 16384
            else:
                break
            self.low *= 2
            self.high *= 2

    def finish(self):
        self.follow += 1
        self.put(0 if self.low < 16384 else 1)
        return ''.join(self.out)


def magnitudes(tables, values, previous):
    """Code one window of magnitudes and return (bits, current context)."""
    pairs = len(values) // 2
    current = [1] * len(previous)
    if not pairs:
        return '', current
    coder = Arithmetic()
    last = max((i for i in range(pairs) if values[2 * i] or values[2 * i + 1]), default=-1)
    for i in range(pairs):
        context = previous[i] << 8
        if i + 1 < len(previous):
            context |= previous[i + 1] << 12
        if i:
            context |= (previous[i - 1] << 4) | current[i - 1]
        if i > 3 and current[i - 3] + current[i - 2] + current[i - 1] < 5:
            context |= 1 << 16
        if i > last:  # ARITH_STOP: one escape, then a zero MSB symbol.
            coder.encode(16, tables.model(context))
            coder.encode(0, tables.model(context + (1 << 17)))
            break
        a, b = abs(values[2 * i]), abs(values[2 * i + 1])
        level = 0
        while (max(a, b) >> level) > 3:
            level += 1
        assert level <= 11
        for k in range(level):
            coder.encode(16, tables.model(context + (min(k, 7) << 17)))
        hi_a, hi_b = a >> level, b >> level
        coder.encode(hi_a | (hi_b << 2), tables.model(context + (min(level, 7) << 17)))
        for k in range(level - 1, -1, -1):
            row = 1 if not hi_a else 0 if not hi_b else 2
            tail = ((a >> k) & 1) | (((b >> k) & 1) << 1)
            coder.encode(tail, tables.lsb[4 * row:4 * (row + 1)])
            hi_a, hi_b = 2 * hi_a + (tail & 1), 2 * hi_b + (tail >> 1)
        current[i] = min(15, a + b + 1)
    return coder.finish(), current


SEQUENCE = {'long': 0, 'start': 1, 'stop-start': 1, 'short': 2, 'stop': 3}


class Writer:
    """CPE and SCE payloads in the order parsed by src/mpegh/cpe.cpp."""

    def __init__(self, tables):
        self.tables = tables
        self.context = {}  # (length, last window context) per signal.

    def bands(self, channel, shape):
        offsets = self.tables.short_offsets if shape == 'short' else self.tables.long_offsets
        return offsets, offsets.index(channel.top)

    def scales(self, channel, offsets, count, width):
        """One scale per band. Bands without terms step towards the next defined
        scale, so that every delta stays within the +-60 codebook."""
        scales = []
        for band in range(count):
            found = {s for k, q, s in channel.terms if offsets[band] <= k % width < offsets[band + 1]}
            assert len(found) <= 1, ('one scale per band', band, found)
            scales.append(found.pop() if found else None)
        defined = [(b, v) for b, v in enumerate(scales) if v is not None]
        if not defined:
            return [100] * count
        for band in range(count):
            if scales[band] is None:
                after = next((v for b, v in defined if b > band), None)
                before = scales[band - 1] if band else after
                target = before if after is None else after
                scales[band] = before + max(-60, min(60, target - before))
        for band in range(1, count):
            assert abs(scales[band] - scales[band - 1]) <= 60, (band, scales)
        return scales

    def channel(self, frame, ch, common_ics, tns_bits, reset):
        channel = frame.channels[ch]
        shape = frame.shape
        short = shape == 'short'
        width = 128 if short else N
        offsets, count = self.bands(channel, shape)
        scales = self.scales(channel, offsets, count, width)
        out = f'{scales[0] if scales else 100:08b}'
        if not common_ics:
            out += self.ics(shape, count)
        out += '0'  # LTPF
        if not frame.independent and not short:
            out += '0' if channel.fdp is None else '1' + f'{channel.fdp:08b}'
        out += '00' if frame.independent else '0'  # alias symmetry
        for band in range(1, count):
            out += self.tables.scale_code[scales[band] - scales[band - 1]]
        out += tns_bits
        if not frame.independent:
            out += str(int(reset))
        values = [0] * N
        for k, q, _ in channel.terms:
            values[k] = q
        state = self.context.get(ch)
        half = width // 2
        if frame.independent or reset or state is None:
            previous = [0] * half
        elif state[0] == half:
            previous = list(state[1])
        else:
            previous = [state[1][i * state[0] // half] for i in range(half)]
        for w in range(N // width):
            window = values[w * width:w * width + offsets[count]]
            coded, current = magnitudes(self.tables, window, previous)
            out += coded
            out += ''.join('1' if v > 0 else '0' for v in window if v)
            previous = current
        self.context[ch] = (half, previous)
        return out + '0'  # FAC

    def ics(self, shape, count):
        out = f'{SEQUENCE[shape]:02b}0'
        if shape == 'short':
            return out + f'{count:04b}' + '1111111'
        return out + f'{count:06b}'

    def frame(self, frame, reset=(True, True), tns_on_lr=False, prefix=''):
        """prefix carries extension element bits that precede the CPE."""
        common = frame.channels[0].top == frame.channels[1].top or frame.stereo
        tns = frame.tns
        out = str(int(frame.independent)) + prefix + '00' + str(int(any(t is not None for t in tns)))
        out += str(int(bool(common)))
        offsets, count = self.bands(frame.channels[0], frame.shape)
        if common:
            out += self.ics(frame.shape, count) + '1'
            out += self.stereo(frame, count)
        out += '0'  # common LTPF
        individual = ['', '']
        if any(t is not None for t in tns):
            if common:
                out += '0'
            out += str(int(tns_on_lr))
            if all(t is not None for t in tns):
                out += '1'
            else:
                out += '0' + str(int(tns[1] is not None))
            for ch in range(2):
                if tns[ch] is not None:
                    individual[ch] = tns_field(tns[ch])
        for ch in range(2):
            out += self.channel(frame, ch, bool(common), individual[ch], reset[ch])
        return out

    def single(self, frame, ch, reset=True):
        """An FD single-channel element without TNS for signal ch of the frame."""
        return '00' + self.channel(frame, ch, False, '', reset)

    def elements(self, frame, metadata=None, resets=None, bed=True):
        """An AU of single-channel elements. OAM metadata follows the leading bed SCE, if any."""
        out = str(int(frame.independent))
        for ch in range(len(frame.channels)):
            if metadata is not None and ch == int(bed):
                out += '10' + f'{len(metadata):08b}' + ''.join(f'{v:08b}' for v in metadata)
            out += self.single(frame, ch, resets[ch] if resets else True)
        return out

    def stereo(self, frame, count):
        if not frame.stereo:
            return '00'
        if frame.stereo[0] == 'ms':
            return '10'
        _, alpha, sign = frame.stereo
        q = round(alpha * 10)
        assert abs(q / 10 - alpha) < 1e-12
        out = '11' + '1' + ('1' if sign < 0 else '0') + '0'  # all bands, direction, real
        if not frame.independent:
            out += '0'  # frequency differential
        pairs = (count + 1) // 2
        return out + self.tables.scale_code[-q] + self.tables.scale_code[0] * (pairs - 1)


def tns_field(code):
    """One forward first-order filter over bands 1-48 with a 4-bit coefficient.

    The filter starts at band 1: libmpegh rejects a filter that reaches band 0.
    """
    return '01' + '1' + f'{48:06b}' + '0001' + '0' + '0' + f'{code & 15:04b}'


# ---------------------------------------------------------------------------
# Authored signals

def voiced(frames, index, amplitude, phase=0., alternate=False):
    """MDCT targets of a stationary harmonic tone on the FDP grid of index.

    Harmonic m lies at m * spacing / 256 lines, i.e. at (m * spacing / 256)
    / (2N) cycles per sample. Amplitudes fall as 1/m, with sign (-1)^(m+1)
    when alternate is set. The forward MDCT uses the sine window and the
    scale of the decoder's synthesis.
    """
    import numpy as np
    step = spacing(index) / 256
    t = np.arange(2 * N)
    window = np.sin(np.pi * (t + .5) / (2 * N))
    basis = np.cos(np.pi / N * (t[:, None] + .5 + N / 2) * (np.arange(BAND_21)[None, :] + .5))
    out = []
    for frame in range(frames):
        x = np.zeros(2 * N)
        m = 1
        while m * step < LINES:
            sign = -1 if alternate and m % 2 == 0 else 1
            x += sign * amplitude / m * np.cos(np.pi * m * step * (frame * N + t) / N + phase * m)
            m += 1
        out.append(list(2 * 32768 * (x * window) @ basis))
    return out


def quantize(value, scale):
    step = 2 ** ((scale - 100) / 4)
    q = int((abs(value) / step) ** .75 + .4054)  # AAC-style dead zone
    return q if value >= 0 else -q


def closed_loop(targets, scale, indices, s1, s2, tops=None, shapes=None, entries=(0,)):
    """Quantize long frames with the reference predictor in the loop.

    indices[t] is the fdp_spacing_index of AU t, None without FDP. The AUs
    in entries are independent and start from an empty history.
    """
    from fixtures.mpegh_fdp import History, advance, predict
    channels = []
    history = History()
    for t, target in enumerate(targets):
        top = tops[t] if tops else BAND_21
        shape = shapes[t] if shapes else 'long'
        prior = History() if t in entries else history
        estimate = predict(prior, top, indices[t], s1, s2)
        terms, lines = [], {}
        for k in range(top):
            residual = target[k] - (512 * estimate[k] if k < LINES else 0)
            q = quantize(residual, scale)
            if q:
                terms.append((k, q, scale))
                if k < LINES:
                    lines[k] = (q, scale)
        history = advance(prior, lines, top, estimate) if top and shape != 'short' else History()
        channels.append(Channel(tuple(terms), top, indices[t]))
    return channels


def object_metadata(bed):
    """OAM for six SCE frames: intra points, one delta on object 0, then holds."""
    points = (*oam.START, oam.END[1])[int(bed):]
    delta = oam.DELTA + '0' * (len(points) - 2)
    return [align(oam.intra(points)), align(delta)] + [align('00' + '0' * len(points))] * 4


def emit(path, rom, tables):
    s1, s2 = taps(rom)
    out = []

    def record(name, frames, comment, resets=None):
        writer = Writer(tables)
        out.extend('# ' + line for line in comment.splitlines())
        out.append(f'{name} = (')
        for i, frame in enumerate(frames):
            payload = align(writer.frame(frame, reset=resets[i] if resets else (True, True))).hex()
            out.append(f'    ({payload!r},\n     {compact(frame)}),')
        out.append(')\n')

    def pair(left, right, **options):
        return [Frame((a, b), independent=(i == 0), **{k: v[i] for k, v in options.items()})
                for i, (a, b) in enumerate(zip(left, right))]

    tone_l, tone_r = voiced(7, 200, .05), voiced(7, 120, -.04, phase=.7)
    on = [None] + [200] * 6
    left = closed_loop(tone_l[:5], 160, on, s1, s2)
    right = closed_loop(tone_r[:5], 158, [None] + [120] * 4, s1, s2)
    voiced_frames = pair(left, right)
    record('VOICED', voiced_frames,
           'Closed-loop harmonic tones on grids 200 (9.12 lines) and 120 (5.96 lines).\n'
           'Every dependent AU enables FDP on both channels.')

    altered = closed_loop(voiced(2, 200, .03, phase=1.1), 150, [None, 200], s1, s2)[1]
    writer = Writer(tables)
    for frame in voiced_frames[:1]:
        writer.frame(frame)
    replacement = Frame((altered, voiced_frames[1].channels[1]))
    out.append('# Replacement for VOICED AU 1 with a different left spectrum. VOICED AUs 2-4')
    out.append('# keep their payloads, so their output changes only through the FDP history.')
    code = align(writer.frame(replacement)).hex()
    out.append(f'VOICED_AU1_ALT = ({code!r},\n                  {compact(replacement)})\n')

    # Independent switches and both ends of the spacing index. Arithmetic
    # contexts continue from the previous AU (no reset) after AU 1.
    mask_l = [None, 200, None, 200, None, 255, 200]
    mask_r = [None, None, 120, 120, None, 0, 120]
    left = closed_loop(tone_l, 160, mask_l, s1, s2)
    right = closed_loop(tone_r, 158, mask_r, s1, s2)
    resets = [(True, True), (True, True)] + [(False, False)] * 5
    record('SWITCHES', pair(left, right),
           'Left only, right only, both, neither, then indices 255 and 0.', resets)

    # A flag below the prediction bandwidth is parsed but predicts nothing.
    # max_sfb 20 ends at line 132, max_sfb 11 at 48 and max_sfb 0 codes nothing.
    tops_l = [BAND_21, BAND_20, BAND_21, 48, BAND_21, 0, BAND_21]
    tops_r = [BAND_21, BAND_21, BAND_20, BAND_21, 48, BAND_21, BAND_21]
    left = closed_loop(tone_l, 160, on, s1, s2, tops_l)
    right = closed_loop(tone_r, 158, [None] + [120] * 6, s1, s2, tops_r)
    record('NARROW', pair(left, right), 'FDP flags with max_sfb ending at or below line 132.')

    # Long, start, eight short (no flag, history cleared), stop, long.
    shapes = ['long', 'long', 'start', 'short', 'stop', 'long', 'long']
    left = closed_loop(tone_l, 160, [None, 200, 200, None, 200, 200, 200], s1, s2, shapes=shapes)
    right = closed_loop(tone_r, 158, [None, 120, 120, None, 120, 120, 120], s1, s2, shapes=shapes)
    left[3] = Channel(((1, 3, 150), (130, -2, 150), (259, 4, 150), (900, 1, 148)), 16)
    right[3] = Channel(((2, -3, 152), (131, 5, 152), (386, -1, 152), (903, 2, 147)), 16)
    record('TRANSITIONS', pair(left, right, shape=shapes),
           'Window sequence changes around an eight-short AU.')

    # FDP precedes TNS and joint stereo. M/S, real prediction, TNS on both
    # channels (one positive, one negative coefficient), then M/S with TNS.
    left = closed_loop(tone_l[:5], 160, [None] + [200] * 4, s1, s2)
    right = closed_loop(tone_r[:5], 160, [None] + [120] * 4, s1, s2)
    stereo = [(), ('ms',), ('real', .3, 1), (), ('real', -.5, -1)]
    tns = [(None, None), (None, None), (None, None), (5, 12), (3, None)]
    record('ORDER', pair(left, right, stereo=stereo, tns=tns),
           'FDP in the coded domain, before TNS, M/S and stereo prediction.')

    # History limits: scale 110 (j < 0, zero gain), q=182 above the 181-entry
    # power table, and q=+-26 at scale 172, whose integer values pass
    # +-31775. Left harmonic 2 of index 200 covers lines 17-19, right
    # harmonic 2 of index 120 covers lines 10-12. Output stays below 0.9.
    first = (Channel(((8, 9, 110), (9, -7, 110), (17, 26, 172), (60, 2, 156)), BAND_21),
             Channel(((5, 182, 140), (6, -3, 140), (11, -26, 172)), BAND_21))
    second = (Channel(((17, -12, 172), (26, -2, 156), (80, 3, 156)), BAND_21, 200),
              Channel(((5, -1, 140), (11, 10, 172)), BAND_21, 120))
    third = (Channel(((18, 1, 156), (27, 1, 156)), BAND_21, 200),
             Channel(((6, 1, 140), (12, -1, 172)), BAND_21, 120))
    record('LIMITS', [Frame(first, independent=True), Frame(second), Frame(third)],
           'Saturated and zero-gain histories.')

    # Scale 184 selects gain 65536. At index zero, line 2 uses both
    # negative peak taps. The next AU consumes the clamped estimate.
    seed = tuple(Channel(((2, q, 184),)) for q in (5, -5))
    predicted = Frame((Channel((), fdp=0), Channel((), fdp=0)))
    record('ROUNDING', [Frame(seed, independent=True), Frame(seed), predicted, predicted],
           'Full-scale signed estimates. The rounding bias takes |r| above INT32_MAX.')

    def separate(name, frames, comment, metadata=None, bed=True):
        writer = Writer(tables)
        out.extend('# ' + line for line in comment.splitlines())
        out.append(f'{name} = (')
        for i, frame in enumerate(frames):
            payload = align(writer.elements(frame, metadata[i] if metadata else None, bed=bed)).hex()
            out.append(f'    ({payload!r},\n     {compact(frame)}),')
        out.append(')\n')

    def signals(*channels):
        return [Frame(tuple(c), independent=(i == 0)) for i, c in enumerate(zip(*channels))]

    def mirror(channel):
        return Channel(tuple((k, -q, s) for k, q, s in channel.terms), channel.top, channel.fdp)

    # One SCE (CICP 1). The lowest (0, 3.0 lines) and highest (255, 20.8
    # lines) fundamentals, with every harmonic in phase or alternating.
    low = closed_loop(voiced(5, 0, .05), 160, [None] + [0] * 4, s1, s2)
    separate('MONO_LOW', signals(low), 'One SCE. Fundamental index 0 (3.0 lines), harmonics in phase.')
    separate('MONO_LOW_MIRROR', signals([mirror(c) for c in low]),
             'MONO_LOW with every coefficient negated. Only the sign bits differ.')
    high = closed_loop(voiced(5, 255, -.06, phase=.4, alternate=True), 158, [None] + [255] * 4, s1, s2)
    separate('MONO_HIGH', signals(high),
             'One SCE. Index 255 (20.8 lines), negative tone with alternating harmonic signs.')
    # A tone on grid 120 predicted on its own grid, then on grids 60 and 200,
    # without FDP, and on its own grid from that history.
    switch = closed_loop(voiced(6, 120, .05, phase=1.3), 160, [None, 120, 60, 200, None, 120], s1, s2)
    separate('MONO_SWITCH', signals(switch), 'One SCE. Grid-120 tone predicted with indices 120, 60, 200, none, 120.')

    # Three object SCEs with low-delay OAM ahead of them: index 200, index
    # 60, and index 255 with the opposite sign and alternating harmonics,
    # without FDP in AU 3. OAM: three intra points, the fixture DELTA on
    # object 0, then no changes.
    first = closed_loop(voiced(6, 200, .04), 160, [None] + [200] * 5, s1, s2)
    second = closed_loop(voiced(6, 60, .05, phase=.9), 158, [None] + [60] * 5, s1, s2)
    third = closed_loop(voiced(6, 255, -.05, phase=.2, alternate=True), 160,
                        [None, 255, 255, None, 255, 255], s1, s2)
    separate('OBJECTS', signals(first, second, third),
             'Three objects. Indices 200, 60 and 255 (negative, alternating, none in AU 3).',
             object_metadata(bed=False), bed=False)
    # A CICP 1 bed ahead of two objects. The objects follow the bed signal.
    separate('OBJECTS_BED', signals(first, second, third),
             'A CICP 1 bed (index 200) and two objects (60, 255) with OAM after the bed.',
             object_metadata(bed=True))

    path.write_text(HEADER + '\n'.join(out))


def emit_hoa(path, rom, tables):
    """HOA transports: one FDP-coded SCE per transport after the HOA extension."""
    from fixtures import mpegh_hoa_fdp as hoa
    s1, s2 = taps(rom)
    # Headers carry direction IDs. Coordinates only affect the discarded scene reference.
    nodes = [(0., 0., 1.)] * 900
    out = []
    for name, plan in hoa.PLANS.items():
        count, early = plan.before
        channels = []
        for k, tone in enumerate(plan.tones):
            grid, amplitude, phase, alternate, scale = tone
            targets = voiced(plan.aus, grid, amplitude, phase, alternate)
            if count:
                targets[:count] = voiced(count, *early[k][:4])
            channels.append(closed_loop(targets, scale, plan.indices[k], s1, s2, entries=plan.entries))
        frames = [Frame(tuple(c), independent=t in plan.entries) for t, c in enumerate(zip(*channels))]
        _, headers, _ = hoa.case(name, frames, s1, s2, nodes)
        writer = Writer(tables)
        out.append(f'# {plan.comment}')
        out.append(f'{name} = (')
        for header, frame in zip(headers, frames):
            plain = writer.elements(frame)
            payload = header + plain[1:]  # HOA header already includes the independent flag.
            out.append(f'    ({align(payload).hex()!r},\n     {align(plain).hex()!r},\n     {compact(frame)}),')
        out.append(')\n')
    path.write_text(HOA_HEADER + '\n'.join(out))


def compact(frame):
    def channel(c):
        scales = {s for _, _, s in c.terms}
        if len(scales) == 1:
            body = ' '.join(f'{k}:{q}' for k, q, _ in c.terms)
            return f'uniform({scales.pop()}, {c.top}, {c.fdp}, {body!r})'
        return repr(c)
    body = ',\n           '.join(channel(c) for c in frame.channels)
    fields = ['(' + body + (',)' if len(frame.channels) == 1 else ')')]
    for name, default in (('independent', False), ('shape', 'long'), ('stereo', ()), ('tns', (None, None))):
        value = getattr(frame, name)
        if value != default:
            fields.append(f'{name}={value!r}')
    return 'Frame(' + ', '.join(fields) + ')'


HEADER = '''# SPDX-License-Identifier: Apache-2.0
"""Generated by tools/author_mpegh_fdp.py. Authored FDP spectra and their AU payloads."""
from .mpegh_fdp import Channel, Frame, uniform

'''


HOA_HEADER = '''# SPDX-License-Identifier: Apache-2.0
"""Generated by tools/author_mpegh_fdp.py. HOA AUs whose transports are FDP-coded SCEs.

Each entry is (AU payload, the same SCEs without the HOA extension, transport spectra). The HOA headers and the
scene reference come from tests/fixtures/mpegh_hoa_fdp.py.
"""
from .mpegh_fdp import Channel, Frame, uniform

'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('rom', help='libmpegh f7ff0ac decoder/ia_core_coder_rom.c')
    parser.add_argument('--output', type=Path, help='stereo, mono and object vectors')
    parser.add_argument('--hoa-output', type=Path, help='HOA and transport vectors')
    args = parser.parse_args()
    if args.output is None and args.hoa_output is None:
        args.output = ROOT / 'tests/fixtures/mpegh_fdp_vectors.py'
        args.hoa_output = ROOT / 'tests/fixtures/mpegh_hoa_fdp_vectors.py'
    try:
        tables = Tables()
    except (ValueError, OSError) as error:
        parser.error(str(error))
    if args.output:
        emit(args.output, args.rom, tables)
    if args.hoa_output:
        emit_hoa(args.hoa_output, args.rom, tables)


if __name__ == '__main__':
    main()
