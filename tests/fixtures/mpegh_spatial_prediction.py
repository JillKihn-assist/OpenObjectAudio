# SPDX-License-Identifier: Apache-2.0
"""Authored HOAPredictionInfo words and direct coarse-grid synthesis."""
from math import pi, sin

from .mpegh_directions import ambient_columns, n3d
from .mpegh_fd import N
from .mpegh_hoa_dynamic import EMPTY, HOLD, RELEASE, ambient, direction
from .mpegh_hoa_higher import directions
from .mpegh_hoa_vectors import SCALAR, VectorField


def predicted(field, base, transitions, gates=None):
    """Each endpoint lists (transport slot, coarse node, linear gain).

    Drive both endpoints from this AU's gain-corrected MDCT signals.
    Specify the audible endpoints explicitly, independently of header order,
    direction ordinals and reassignment syntax.
    """
    grid = (ambient_columns(1) if field.order == 1 else
            [n3d(*p) for p in directions(field.order)])
    signals = [field.dry(slot, [(0, ())] * len(transitions)) for slot in range(field.transports)]
    expected = []
    for au, (old, new) in enumerate(transitions):
        gate = gates.get(au) if gates else None
        for i in range(N):
            t = au*N+i
            w = sin(pi*i/(2*N))**2
            extra = [0.] * len(grid)
            for entries, fade in ((old, 1-w), (new, w)):
                for slot, target, gain in entries:
                    signal = signals[slot][t] * .5**(slot % 3)
                    for acn in range(len(grid)):
                        extra[acn] += signal * gain * fade * grid[target][acn]
            if gate:
                acn, weight = gate
                extra[acn] *= weight(w)
            expected.append(tuple(x+y for x, y in zip(base[t], extra)))
    return expected


def multiple(nodes):
    """Two directional sources, an ambient W and three coarse-grid targets."""
    field = VectorField(3, 0, 3)
    slots = direction(1), direction(900)
    # Targets 0 and 15. All source ordinals precede all gain words.
    pairs = '0110' '1001' '0000' '0101' '0011' '0111'
    mask = '10' '1000000000000001' + pairs
    # Reverse listing leaves the per-target source order unchanged.
    listed = '11' '01' '1111' '0000' + pairs
    a = [(0, 0, 1/16), (1, 0, 11/16), (1, 15, 7/16), (0, 15, 15/16)]
    # Three listed targets, with a spare source on the final target.
    other = ('11' '10' '0100' '1001' '1100' '1001' '0110' '1000'
             '0001' '0010' '0011' '0100' '0101')
    b = [(1, 4, 3/16), (0, 4, 5/16), (0, 9, 7/16), (1, 9, 9/16), (1, 12, 11/16)]
    words = mask, other, '0', listed, mask
    units = [dict(independent=i in (0, 3), slots=slots, prediction=p, refresh=i == 1)
             for i, p in enumerate(words)]
    base = field.expected([(n3d(*nodes[0]), n3d(*nodes[899]))] * len(units))
    return field, units, predicted(field, base, [((), a), (a, b), (b, ()), ((), a), (a, a)])


def handoff(nodes, *, interrupted=False):
    """The second transport is the first direction. ACN 3 changes owner."""
    field = VectorField(2, 0, 3, diff=1)
    first = EMPTY, ambient('10', 1), HOLD, RELEASE, EMPTY
    # Second order carries a single explicit node with no count bits.
    word = '11' '1000' '10' '0111'
    units = [dict(independent=i == 0, slots=(slot, direction(900)), prediction=word, refresh=i == 1)
             for i, slot in enumerate(first)]
    base = field.expected([(acn, n3d(*nodes[899])) for acn in (None, 3, 3, 3, None)])
    endpoint = [(1, 8, 15/16)]
    if interrupted:
        # Prediction ends as the extra ambient slot enters, then resumes
        # on release. Each transition has only its own prediction window.
        units[1]['prediction'] = units[2]['prediction'] = '0'
        off, on = (), endpoint
        transitions = [(off, on), (on, off), (off, off), (off, on), (on, on)]
        return field, units, predicted(field, base, transitions)
    transitions = [((), endpoint)] + [(endpoint, endpoint)] * 4
    gates = {1: (3, lambda w: 1-w), 2: (3, lambda w: 0.), 3: (3, lambda w: w)}
    return field, units, predicted(field, base, transitions, gates)


def maximum(nodes):
    """Four sources per node, first one node and then all 16 nodes."""
    field = VectorField(3, 1, 8, num_sources=4, gain_bits=16)
    slots = direction(1), direction(0), direction(700), direction(900)
    # Ordinals 4,2,1,3 span three-bit fields. The second direction is
    # absent from the direct sound but still supplies a prediction signal.
    sources = '100' '010' '001' '011'
    first = '11' '00' '1111' + sources + ''.join(f'{q:016b}' for q in (32767, 16383, 0, 33))
    a = [(3, 15, 65535/65536), (1, 15, 32767/65536), (0, 15, 1/65536), (2, 15, 67/65536)]
    second = '10' + '1'*16 + sources*16 + ''.join(f'{k*31:016b}' for k in range(64))
    b = [(ch, node, (1+62*(4*node+j))/65536) for node in range(16)
         for j, ch in enumerate((3, 1, 0, 2))]
    units = [dict(independent=i == 0, slots=slots, prediction=p) for i, p in enumerate((first, second))]
    base = field.expected([(n3d(*nodes[0]), None, n3d(*nodes[699]), n3d(*nodes[899]))] * 2)
    return field, units, predicted(field, base, [((), a), (a, b)])


def switched(nodes):
    """An AU without any direction slot has no prediction header."""
    field = VectorField(2, 0, 2, time=7, cosine=True)
    words = bytes(range(0, 225, 28))
    units = [dict(independent=True, slots=(direction(1),), prediction='11' '0111' '10' '0011'),
             dict(independent=False, slots=(SCALAR,), vectors=words, prediction=''),
             dict(independent=False, slots=(direction(900),), prediction='0')]
    base = field.interpolated([(n3d(*nodes[0]),), (field.column(words),), (n3d(*nodes[899]),)])
    a = [(0, 7, 7/16)]
    return field, units, predicted(field, base, [((), a), (a, ()), ((), ())])


def regrouped(nodes):
    """Source holes and direction ordinals that move with added and removed slots.

    Transport 1 is empty between directions, so ordinals skip it. Each
    endpoint names a transport. The same transport keeps its prediction
    while its ordinal, its entry position and the target listing change.
    """
    field = VectorField(3, 0, 5, num_sources=3)
    present = (direction(1), EMPTY, direction(700), direction(900))
    added = (direction(1), direction(450), direction(700), direction(900))
    removed = (EMPTY, direction(450), direction(700), direction(900))
    mask = lambda *ids: '10' + ''.join('1' if k in ids else '0' for k in range(16))
    gains = lambda *q: ''.join(f'{x:04b}' for x in q)
    # Node 2 takes transport 3 (ordinal 3) behind a zero. Node 11 takes
    # transports 2 and 0 around a zero. Gains follow the nonzero entries.
    first = mask(2, 11) + '00' '11' '00' + '10' '00' '01' + gains(5, 3, 6)
    # The same endpoints listed in reverse, with the entries moved.
    again = '11' '01' '1011' '0010' + '11' '00' '00' + '00' '01' '10' + gains(5, 6, 3)
    # Transport 1 enters, so transports 2 and 3 become ordinals 3 and 4.
    # Transport 0 is still a direction but no longer a source.
    grown = mask(2, 5, 11) + '000' '000' '100' + '010' '000' '000' + '000' '011' '000' + gains(5, 1, 3)
    # Transport 0 leaves: ordinals 1 to 3 are transports 1 to 3.
    shrunk = mask(2, 5, 11) + '00' '11' '00' + '00' '00' '01' + '10' '00' '00' + gains(5, 1, 3)
    # Node 2 stays listed without any source and fades out.
    emptied = mask(2, 5, 11) + '00' '00' '00' + '01' '00' '00' + '00' '00' '10' + gains(1, 3)
    units = [dict(independent=i == 0, slots=s, prediction=p) for i, (s, p) in enumerate(
        ((present, first), (present, again), (added, grown), (removed, shrunk), (removed, emptied)))]
    column = lambda slot: None if slot == EMPTY else n3d(*nodes[int(slot[2:], 2) - 1])
    base = field.expected([tuple(column(s) for s in u['slots']) for u in units])
    a = [(3, 2, 11/16), (2, 11, 7/16), (0, 11, 13/16)]
    b = [(3, 2, 11/16), (1, 5, 3/16), (2, 11, 7/16)]
    c = [(1, 5, 3/16), (2, 11, 7/16)]
    return field, units, predicted(field, base, [((), a), (a, a), (a, b), (b, b), (b, c)])


def reused(nodes, slot):
    """A source transport becomes ambient or empty, then a new direction reuses it.

    The old prediction on that transport ends with the reassignment. The new
    direction's prediction starts from zero.
    """
    field = VectorField(2, 0, 3, diff=1)
    entering = slot == 'ambient'
    second = (ambient('00', 1) if entering else EMPTY, HOLD if entering else EMPTY,
              RELEASE if entering else EMPTY)
    slots = [(direction(1), direction(900))] + [(s, direction(900)) for s in second] + \
            [(direction(450), direction(900))]
    # Node 3 from transport 0 and node 8 from transport 1, each behind or
    # before a zero entry.
    words = ['10' '000100001' '01' '00' '00' '10' '0101' '0010'] + ['10' '000000001' '0' '1' '0010'] * 3 + \
            ['10' '000100001' '00' '01' '10' '00' '0110' '0010']
    units = [dict(independent=i == 0, slots=s, prediction=p, refresh=i == 1)
             for i, (s, p) in enumerate(zip(slots, words))]
    route = 1 if entering else None
    base = field.expected([(n3d(*nodes[0]), n3d(*nodes[899]))] + [(route, n3d(*nodes[899]))] * 3 +
                          [(n3d(*nodes[449]), n3d(*nodes[899]))])
    kept, a = [(1, 8, 5/16)], [(0, 3, 11/16), (1, 8, 5/16)]
    b = [(0, 3, 13/16), (1, 8, 5/16)]
    gates = {1: (1, lambda w: 1-w), 2: (1, lambda w: 0.), 3: (1, lambda w: w)} if entering else None
    return field, units, predicted(field, base, [((), a), (kept, kept), (kept, kept), (kept, kept), (kept, b)],
                                   gates)


def signed_gain(q, bits):
    """PredGains as a b-bit two's complement integer q (OOA reading)."""
    return (q + .5) / 2**(bits-1)


def unsigned_gain(q, bits):
    """The same code read as an unsigned integer, as libmpegh f7ff0ac does."""
    return (q % 2**bits + .5) / 2**(bits-1)


def signed_code(q, bits):
    return f'{q & ((1 << bits) - 1):0{bits}b}'


def extremes(nodes, gain=signed_gain):
    """Sixteen-bit gain codes at both ends of the two's complement range.

    AU 0: node 15 takes the largest, the smallest, minus one and zero.
    AU 1: all 16 nodes take 64 codes stepped across the whole code space.
    AU 2: AU 0 with each q replaced by -q-1, so every gain changes sign
    and the faded prediction passes through zero halfway.
    """
    field = VectorField(3, 1, 8, num_sources=4, gain_bits=16)
    slots = direction(1), direction(0), direction(700), direction(900)
    # Ordinals 4, 2, 1, 3 are transports 3, 1, 0, 2.
    sources, transports = '100' '010' '001' '011', (3, 1, 0, 2)
    first = 32767, -32768, -1, 0
    second = [-32768 + 1040*k for k in range(63)] + [32767]
    third = tuple(-q-1 for q in first)
    codes = lambda qs: ''.join(signed_code(q, 16) for q in qs)
    words = ('11' '00' '1111' + sources + codes(first), '10' + '1'*16 + sources*16 + codes(second),
             '11' '00' '1111' + sources + codes(third))
    units = [dict(independent=i == 0, slots=slots, prediction=p) for i, p in enumerate(words)]
    base = field.expected([(n3d(*nodes[0]), None, n3d(*nodes[699]), n3d(*nodes[899]))] * 3)
    a = [(ch, 15, gain(q, 16)) for ch, q in zip(transports, first)]
    b = [(ch, node, gain(second[4*node+j], 16)) for node in range(16) for j, ch in enumerate(transports)]
    c = [(ch, 15, gain(q, 16)) for ch, q in zip(transports, third)]
    return field, units, predicted(field, base, [((), a), (a, b), (b, c)])


def cancelled(nodes, gain=signed_gain):
    """One-bit gains of opposite sign on the same source cancel exactly.

    Direction 0 has no direct sound and there is no ambient group, so only
    the prediction is audible. AUs 0 and 4 are silent. In between, node 0
    takes q = -1 twice and node 3 takes q = 0 twice.
    """
    field = VectorField(1, -1, 1, num_sources=2, gain_bits=1)
    slots = (direction(0),)
    cancel = ((0, -1),) * 4
    plans = cancel, ((-1, -1),) + cancel[1:], cancel[:3] + ((0, 0),), cancel, cancel
    words = ['10' '1111' + '11'*4 + ''.join(signed_code(q, 1) for pair in plan for q in pair) for plan in plans]
    units = [dict(independent=i == 0, slots=slots, prediction=p) for i, p in enumerate(words)]
    base = field.expected([(None,)] * len(units))
    ends = [[(0, node, gain(q, 1)) for node, pair in enumerate(plan) for q in pair] for plan in plans]
    return field, units, predicted(field, base, list(zip([()] + ends, ends)))


def summed(nodes, gain=signed_gain):
    """Three sources per node with mixed signs, five-bit gains.

    AU 1 negates every q as -q-1. AU 2 is independent and lists one other
    node. AU 3 returns to AU 0, so each node fades between opposite sums.
    """
    field = VectorField(2, 0, 4, num_sources=3, gain_bits=5)
    slots = direction(1), direction(450), direction(900)
    ordinals = lambda *o: ''.join(f'{x:02b}' for x in o)
    codes = lambda *qs: ''.join(signed_code(q, 5) for q in qs)
    mask = lambda *ids: '10' + ''.join('1' if k in ids else '0' for k in range(9))
    # Node 0: largest, smallest and minus one. Node 4: three of one sign
    # bar zero. Node 8: the smallest code from every source.
    plan = {0: ((1, 15), (2, -16), (3, -1)), 4: ((3, 7), (1, -8), (2, 0)), 8: ((2, -16), (3, -16), (1, -16))}
    other = {6: ((1, -3), (3, -14), (2, 13))}
    negated = {node: tuple((o, -q-1) for o, q in entries) for node, entries in plan.items()}

    def word(entries, listed=False):
        ids = sorted(entries)
        # Second order lists at most one node, without count bits.
        head = '11' + f'{ids[0]:04b}' if listed else mask(*ids)
        return (head + ''.join(ordinals(*(o for o, _ in entries[i])) for i in ids) +
                codes(*(q for i in ids for _, q in entries[i])))

    def ends(entries):
        return [(o-1, node, gain(q, 5)) for node in sorted(entries) for o, q in entries[node]]

    words = word(plan), word(negated), word(other, listed=True), word(plan)
    units = [dict(independent=i in (0, 2), slots=slots, prediction=p) for i, p in enumerate(words)]
    base = field.expected([(n3d(*nodes[0]), n3d(*nodes[449]), n3d(*nodes[899]))] * 4)
    a, b, c = ends(plan), ends(negated), ends(other)
    return field, units, predicted(field, base, [((), a), (a, b), (b, c), (c, a)])
