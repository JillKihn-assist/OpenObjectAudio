# SPDX-License-Identifier: Apache-2.0
"""OOA automatic panning reference based on ETSI TS 103 584 §§6.3.3 and 6.5."""
from itertools import combinations
import math


# Physical OOA output order. DTS azimuth increases to the right.
_FRONT = {"front_left": (-30, 0), "front_right": (30, 0), "centre": (0, 0), "lfe": None}
_FIVE = {**_FRONT, "surround_left": (-110, 0), "surround_right": (110, 0)}
_SEVEN = {**_FRONT, "side_left": (-90, 0), "side_right": (90, 0),
          "rear_left": (-135, 0), "rear_right": (135, 0)}
_TOP = {"top_front_left": (-30, 30), "top_front_right": (30, 30),
        "top_rear_left": (-135, 30), "top_rear_right": (135, 30)}
LAYOUTS = {"7.1": _SEVEN, "5.1.4": {**_FIVE, **_TOP}, "7.1.4": {**_SEVEN, **_TOP}}


def _xyz(az, el):
    a, e = math.radians(az), math.radians(el)
    return math.cos(e) * math.cos(a), math.cos(e) * math.sin(a), math.sin(e)


def _volume(a, b, c):
    return (a[0] * (b[1] * c[2] - b[2] * c[1]) + a[1] * (b[2] * c[0] - b[0] * c[2])
            + a[2] * (b[0] * c[1] - b[1] * c[0]))


def _triangulations(polygon):
    """Choose the triangle touching the closing edge and split at its apex."""
    if len(polygon) == 2:
        yield ()
    for i in range(1, len(polygon) - 1):
        face = {polygon[0], polygon[i], polygon[-1]}
        for left in _triangulations(polygon[:i + 1]):
            for right in _triangulations(polygon[i:]):
                yield (face, *left, *right)


def _surface(points, ray):
    """Minimize sum(g) under Vg = ray, g >= 0 by enumerating feasible bases.

    Vg / sum(g) lies in the convex hull. Minimum sum reaches the farthest
    intersection on this ray. Ties are the overlapping solutions of §6.5.3.
    Indexing by nonzero coefficients counts a common edge just once.
    """
    solutions = {}
    for indices in combinations(range(len(points)), 3):
        a, b, c = (points[i] for i in indices)
        det = _volume(a, b, c)
        if abs(det) < 1e-12:
            continue
        g = _volume(ray, b, c) / det, _volume(a, ray, c) / det, _volume(a, b, ray) / det
        if min(g) >= -1e-10:
            active = {i: x for i, x in zip(indices, g) if x > 1e-10}
            solutions[tuple(active)] = active
    optimum = min(sum(g.values()) for g in solutions.values())
    outer = [g for g in solutions.values() if sum(g.values()) < optimum + 1e-10]
    # OOA convention for the coplanar 5- and 7-sided virtual caps. Average
    # one interpolant per triangulation, including one on a shared edge.
    # Virtual points enter this hemisphere in cyclic order.
    cap = tuple(i for i, p in enumerate(points) if p[2])
    if len(cap) > 4 and len(outer) > 1 and all(i in cap for g in outer for i in g):
        outer = [next(g for g in outer if any(g.keys() <= triangle for triangle in mesh))
                 for mesh in _triangulations(cap)]
    return [sum(g.get(i, 0.) for g in outer) / len(outer) for i in range(len(points))]


def _spread(ring, count, az):
    # §6.3.3.6. The three rays hit horizontal edges. Solve these by the
    # sine rule, retaining their unnormalized magnitudes for power addition.
    power = [0.] * count
    for offset, db in ((-45, -3), (0, 0), (45, -3)):
        angle = (az + offset) % 360
        for (a, i), (b, j) in zip(ring, ring[1:]):
            if a <= angle < b:
                scale = 10 ** (db / 10) / math.sin(math.radians(b - a)) ** 2
                power[i] += scale * math.sin(math.radians(b - angle)) ** 2
                power[j] += scale * math.sin(math.radians(angle - a)) ** 2
                break
    return [math.sqrt(x) for x in power]


def auto_panner(layout):
    """Return normalized physical gains for the given automatic layout."""
    physical = [(i, loc) for i, loc in enumerate(layout.values()) if loc is not None]
    ring = sorted((az % 360, i) for i, (az, el) in physical if el == 0)
    # Each layout has a centre at 0 degrees and all horizontal gaps < 180.
    ring.append((360, ring[0][1]))
    hemispheres = {}
    for sign in (-1, 1):
        points, columns = [], []
        for i, (az, el) in physical:
            if sign * el >= 0:
                points.append(_xyz(az, el))
                columns.append([float(i == j) for j in range(len(layout))])
        if len(points) == len(ring) - 1:
            for az, _ in ring[:-1]:
                points.append(_xyz(az, sign * 45))
                columns.append(_spread(ring, len(layout), az))
        hemispheres[sign] = points, columns

    def pan(az, el):
        points, columns = hemispheres[1 if el >= 0 else -1]
        gains = _surface(points, _xyz(az, el))
        feeds = [sum(x * g for x, g in zip(row, gains)) for row in zip(*columns)]
        norm = math.hypot(*feeds)
        return [x / norm for x in feeds]

    return pan
