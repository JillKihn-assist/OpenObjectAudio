# SPDX-License-Identifier: Apache-2.0
"""ETSI TS 103 584 unit-sphere panning and OOA radial and angular extent."""
from itertools import combinations, product
import math


# Physical OOA output order. DTS azimuth increases to the right.
_FRONT = {"front_left": (-30, 0), "front_right": (30, 0), "centre": (0, 0), "lfe": None}
_FIVE = {**_FRONT, "surround_left": (-110, 0), "surround_right": (110, 0)}
_SEVEN = {**_FRONT, "side_left": (-90, 0), "side_right": (90, 0),
          "rear_left": (-135, 0), "rear_right": (135, 0)}
_TOP = {"top_front_left": (-30, 30), "top_front_right": (30, 30),
        "top_rear_left": (-135, 30), "top_rear_right": (135, 30)}
LAYOUTS = {"5.1": _FIVE, "7.1": _SEVEN, "5.1.4": {**_FIVE, **_TOP}, "7.1.4": {**_SEVEN, **_TOP}}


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
    # Independent columns have unique coefficients. If a tie already
    # represents the ray on an edge, a basis containing that edge is
    # the same solution up to the feasibility tolerance.
    outer = [g for g in outer if not any(h.keys() < g.keys() for h in outer)]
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


def point_panner(layout):
    """Return normalized physical gains for one direction on the unit sphere."""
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
        if layout == _FIVE:
            # TS 103 584 Tables 34 and 60. Fold virtual speakers into
            # physical feeds before normalizing the joint contribution.
            near, far = 10 ** (-0.4576 / 20), 10 ** (-10 / 20)
            points.extend(_xyz(az, sign * 45) for az in (-45, 45, -135, 135))
            columns.extend(((1, 0, 0, 0, 0, 0), (0, 1, 0, 0, 0, 0),
                            (0, 0, 0, 0, near, far), (0, 0, 0, 0, far, near)))
        elif len(points) == len(ring) - 1:
            for az, _ in ring[:-1]:
                points.append(_xyz(az, sign * 45))
                columns.append(_spread(ring, len(layout), az))
        hemispheres[sign] = points, columns

    def pan(az, el):
        # A wide meridian can continue past a pole and cross the equator.
        ray = _xyz(az, el)
        points, columns = hemispheres[1 if ray[2] >= 0 else -1]
        gains = _surface(points, ray)
        feeds = [sum(x * g for x, g in zip(row, gains)) for row in zip(*columns)]
        norm = math.hypot(*feeds)
        return [x / norm for x in feeds]

    return pan


def _bins(span, step):
    """Midpoint and normalized measure of each cell, including the last partial one."""
    for i in range(math.ceil(span / step)):
        left, right = i * step, min((i + 1) * step, span)
        yield (left + right) / 2, (right - left) / span


def _angles(centre, width):
    if not width:
        yield centre, 1
        return
    # Divide the full width into 30 degree cells. Each corresponds to
    # two mirrored 15 degree cells on opposite sides of the centre.
    full = max(0., (width - 330) / 30)
    for origin, span, fraction in ((centre, width, 1 - full), (0, 360, full)):
        if fraction:
            for midpoint, weight in _bins(span, 30):
                yield origin - midpoint / 2, fraction * weight / 2
                yield origin + midpoint / 2, fraction * weight / 2


def _directions(az, el, w, h, arc):
    """Weighted rays from spherical direct geodesics, bearings from north."""
    if not arc or not h:
        for (lon, a), (lat, b) in product(_angles(az, w), _angles(el, h)):
            yield lon, lat, a * b
        return

    # Blend the partial cap with a fixed, complete sphere in the last
    # interval. The six equal-area rings are uniform in latitude sine.
    full = max(0., (h - 300) / 60)
    if full:
        for z in (-5, -3, -1, 1, 3, 5):
            for bearing in range(15, 360, 30):
                yield bearing, math.degrees(math.asin(z / 6)), full / 72
    if full == 1:
        return
    # The spherical area fraction out to angular distance d is
    # sin²(d/2) / sin²(h/4). Invert it directly for narrow apertures.
    rim = math.sin(math.radians(h / 4))
    sin_lat, cos_lat = math.sin(math.radians(el)), math.cos(math.radians(el))
    arc_centres = list(_angles(az, w))
    for midpoint, area in _bins(h, 60):
        distance = 2 * math.asin(rim * math.sqrt(midpoint / h))
        sin_d, cos_d = math.sin(distance), math.cos(distance)
        ray_weight = (1 - full) * area / 12
        for bearing in range(15, 360, 30):
            if abs(el) == 90:
                # At either pole the arc collapses to one origin.
                lat = 90 - math.degrees(distance)
                yield bearing, -lat if el < 0 else lat, ray_weight
                continue
            # Blend the local bearing grid with one fixed to the pole.
            # At the north pole, increasing the longitude of the starting
            # point rotates true north by the same amount, south reverses it.
            for lon, share in arc_centres:
                fixed = bearing + (lon if el > 0 else -lon)
                for angle, weight in ((bearing, cos_lat**2), (fixed, sin_lat**2)):
                    if not weight:
                        continue
                    t = math.radians(angle)
                    north, east = sin_d * math.cos(t), sin_d * math.sin(t)
                    # Cancel the common cos(latitude) before evaluating the
                    # longitude difference, preserving precision near a pole.
                    forward = cos_lat * cos_d - sin_lat * north
                    up = sin_lat * cos_d + cos_lat * north
                    delta = math.atan2(east, forward)
                    lat = math.atan2(up, math.hypot(east, forward))
                    yield lon + math.degrees(delta), math.degrees(lat), weight * share * ray_weight


def extent_gains(pan, az, el, radius, auxiliary, first, second, arc):
    """Average the physical power of each ray at each radial endpoint."""
    beams, weights = zip(*((pan(a, e), k) for a, e, k in _directions(az, el, first, second, arc)))
    uniform = 1 / (len(beams[0]) - 1)
    total = math.fsum(weights)

    def power(r, p):
        return p / r**2 if r >= 1 else uniform + r * (p - uniform)

    gains = []
    for ch, samples in enumerate(zip(*beams)):
        p = math.fsum(k * x * x for k, x in zip(weights, samples)) / total
        gains.append(0. if ch == 3 else math.sqrt((power(radius, p) + power(auxiliary, p)) / 2))
    return gains
