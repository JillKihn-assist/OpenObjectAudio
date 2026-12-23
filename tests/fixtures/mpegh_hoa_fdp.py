# SPDX-License-Identifier: Apache-2.0
"""HOA transport channels coded with frequency-domain prediction (FDP).

Each transport is an FD single-channel element carrying its own harmonic
tone on an FDP grid. The transport reference is the integer FDP reference
and direct synthesis of tests/fixtures/mpegh_fdp.py. The scene reference
applies the existing HOA fixture models (ambient routing, direction and
vector interpolation, spatial prediction) to that transport PCM, so the
prediction is evaluated per transport before any spatial reconstruction.
"""
from dataclasses import dataclass
from functools import lru_cache, partial
from math import ldexp, pi, sin

from .mpegh_directions import ambient_columns
from .mpegh_fd import N, align, bits
from .mpegh_fdp import reference
from .mpegh_hoa_dynamic import HOLD, RELEASE, ambient
from .mpegh_hoa_vectors import VectorField, alternating
from .mpegh_spatial_prediction import multiple


@lru_cache(maxsize=None)
def transports(frames, s1, s2):
    """FDP reconstruction of every transport, as [sample][transport]."""
    return reference(list(frames), list(s1), list(s2))


@dataclass(frozen=True)
class FdpField(VectorField):
    """Transport k carries signal k of the authored FDP frames.

    frame() returns the AU header and the HOA extension as a bit string.
    The FDP single-channel elements follow it in the authored payload.
    """
    signals: tuple = ()
    taps: tuple = ((), ())

    def dry(self, slot, frames):
        pcm = transports(self.signals, *self.taps)
        return [row[slot] for row in pcm[:len(frames) * N]]

    def metadata(self, absolute, slots, vectors=b'', prediction='0', gains=None):
        # As VariableField.metadata, with optional unary gain changes on
        # dependent AUs: {transport: change}, -1 '01', +1 '001', not immediate.
        if absolute or not gains:
            return super().metadata(absolute, slots, vectors, prediction)
        data = '0'
        for ch in range(self.transports):
            if ch < len(slots):
                data += slots[ch]
            data += {-1: '01', 0: '1', 1: '001'}[gains.get(ch, 0)] + '0'
        data += vectors if isinstance(vectors, str) else bits(vectors)
        if any(s.startswith('00') for s in slots):
            data += prediction
        return align(data)

    def frame(self, independent, slots, *, prefix='', refresh=False, suffix=b'', vectors=b'',
              prediction='0', gains=None):
        metadata = self.metadata(independent or refresh, slots, vectors, prediction, gains) + suffix
        return f'{int(independent)}{prefix}10{len(metadata):08b}' + bits(metadata)


# Transport tones: (fdp_spacing_index of the tone grid, amplitude, phase,
# alternating harmonic signs, scale factor). Each plan lists the FDP index of
# every transport and AU, with None for an AU without FDP on that transport.
TONES = ((200, .04, 0., False, 160), (120, -.05, .7, False, 158),
         (60, .05, 1.3, True, 160), (255, -.06, .4, True, 158))
OTHER = ((90, .05, .2, False, 160), (230, .04, 1.9, True, 158),
         (30, -.05, .5, False, 160), (170, .05, 1.1, True, 158))


@dataclass(frozen=True)
class Plan:
    aus: int
    entries: tuple            # Independent AUs.
    tones: tuple              # One tone per transport.
    indices: tuple            # Per transport, per AU: fdp_spacing_index or None.
    build: object             # build(field factory, nodes) -> (field, headers, expected)
    nodes: bool = False       # The plan addresses direction IDs.
    before: tuple = (0, ())   # (AU count, tones) that replace the first AUs.
    comment: str = ''


def on(aus, index, entries=(0,), off=()):
    return tuple(None if t in entries or t in off else index for t in range(aus))


def gained(field, routes, gains, resets=(0,)):
    """Ambient routing with gain changes. routes[au] lists the ACN of each
    variable slot. The fixed ambient transports follow the variable slots.
    An absolute AU sets exponent ch % 3. A change c divides the AU by
    2^e (0.75 + 0.25 cos(pi i / 1023))^c, then e -= c, as in Field.reference."""
    dry = [field.dry(ch, [()] * len(routes)) for ch in range(field.transports)]
    fixed = ambient_columns(field.minimum) if field.minimum >= 0 else []
    size = (field.order + 1)**2
    pcm = []
    for au, row in enumerate(routes):
        if au in resets:
            exponents = [ch % 3 for ch in range(field.transports)]
        changes = gains.get(au, {})
        columns = [[float(k == acn) for k in range(size)] for acn in row] + [list(c) for c in fixed]
        for i in range(N):
            ramp = 1 - .5 * sin(pi * i / (2 * (N - 1)))**2
            values = [0.] * size
            for ch, column in enumerate(columns):
                sample = dry[ch][au * N + i] / ldexp(ramp ** changes.get(ch, 0), exponents[ch])
                for k, coefficient in enumerate(column):
                    values[k] += coefficient * sample
            pcm.append(tuple(values))
        exponents = [e - changes.get(ch, 0) for ch, e in enumerate(exponents)]
    return pcm


def acn_build(make, nodes, *, entry=False):
    """Order 2, a fixed W transport and three ambient transports (ACN 1-3).

    Without entry, transports 0 and 1 release ACN 3 and ACN 1 in AU 2 and
    take over each other's coefficient in AU 3, while their FDP continues.
    With entry, AU 3 is independent and repeats the AU 0 assignment.
    Gains change on dependent AUs while FDP continues.
    """
    field = make(2, 0, 4, diff=1)
    start = (ambient('10', 1), ambient('00', 1), ambient('01', 1))
    hold = (HOLD,) * 3
    if entry:
        entries = (0, 3)
        slots = [start, hold, hold, start, hold, hold]
        routes = [(3, 1, 2)] * 6
        gains = {1: {0: -1}, 2: {2: 1}, 4: {1: 1, 3: -1}}
    else:
        entries = (0,)
        slots = [start, hold, (RELEASE, RELEASE, HOLD), (ambient('00'), ambient('10'), HOLD), hold, hold]
        routes = [(3, 1, 2)] * 3 + [(1, 3, 2)] * 3
        gains = {2: {0: -1, 2: 1}, 3: {1: -1, 3: 1}, 4: {0: 1}}
    headers = [field.frame(au in entries, s, gains=gains.get(au)) for au, s in enumerate(slots)]
    return field, headers, gained(field, routes, gains, entries)


def directions_build(make, nodes):
    """Order 2, W fixed, two variable transports. The transports exchange
    directions 1 and 450 for 900 and 1 in AU 2. Transport 0 then carries
    vectors in AUs 3-4 and direction 900 again in AU 5. A 1,024-point
    cosine vector window keeps the two cross-type windows complementary."""
    field = make(2, 0, 3, time=7, cosine=True)
    a, b = bytes(range(3, 255, 28)), bytes(range(250, 30, -27))
    targets = [(1, 450), (1, 450), (900, 1), (a, 1), (b, 450), (900, 450)]
    headers, expected = alternating(field, nodes, targets)
    return field, headers, expected


def prediction_build(make, nodes):
    """multiple() of the spatial prediction fixture: two directional transports
    feed a coarse-grid prediction. Its sources are FDP-predicted transports."""
    field, units, expected = multiple(nodes, make=make)
    return field, [field.frame(**u) for u in units], expected


PLANS = {
    'HOA_FDP_ACN': Plan(6, (0,), TONES, (on(6, 200), on(6, 120, off=(3,)), on(6, 60), on(6, 255)),
                        acn_build, comment='Ambient ACN 3/1/2 and fixed W; transports 0 and 1 swap ACNs in AU 3.'),
    'HOA_FDP_ENTRY': Plan(6, (0, 3), TONES, tuple(on(6, t[0], (0, 3)) for t in TONES),
                          partial(acn_build, entry=True), comment='Independent AUs 0 and 3.'),
    'HOA_FDP_ENTRY_OTHER': Plan(6, (0, 3), TONES, tuple(on(6, o[0], (0, 3))[:3] + on(6, t[0], (0, 3))[3:]
                                                        for o, t in zip(OTHER, TONES)),
                                partial(acn_build, entry=True), before=(3, OTHER),
                                comment='Other tones in AUs 0-2. AUs 3-5 equal HOA_FDP_ENTRY.'),
    'HOA_FDP_DIRECTIONS': Plan(6, (0,), TONES[:3], (on(6, 200, off=(4,)), on(6, 120), on(6, 60)),
                               directions_build, nodes=True,
                               comment='Directions 1/450 exchanged in AU 2, vectors on transport 0 in AUs 3-4.'),
    'HOA_FDP_PREDICTION': Plan(5, (0, 3), TONES[:3], (on(5, 200, (0, 3)), on(5, 120, (0, 3)), on(5, 60, (0, 3))),
                               prediction_build, nodes=True,
                               comment='Spatial prediction from two FDP-predicted directional transports.'),
}


def case(name, frames, s1, s2, nodes=None):
    """Field, HOA headers and ACN/N3D reference of one authored sequence."""
    plan = PLANS[name]
    make = partial(FdpField, signals=tuple(frames), taps=(tuple(s1), tuple(s2)))
    return plan.build(make, nodes)
