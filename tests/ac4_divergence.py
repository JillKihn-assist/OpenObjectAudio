# SPDX-License-Identifier: Apache-2.0
"""Self-authored AC-4 divergence, from OAMD fields to speaker gains and PCM."""
import ctypes as C
import math
import sys
import unittest

from ac4_ajoc_cli import frame
from ac4_direct_qmf import direct
from ac4_zones import zone
from fixtures.ac4_adaptive import packet, timing


def divergence(mode, code=0):
    # TS 103 190-2 tables 105, 109–111. Only the divergence group is present.
    fields = [(0, 1), (8, 4), (mode, 2)]
    if mode != 1:
        fields.append((code, 2 if mode == 0 else 6))
    return fields + [(0, 1)]  # No additional table.


def point(data, *, x=31, y=0, z=0, mask=None, snap=False, gain=None):
    basic = [(1, 2)] if gain is None else [(0, 4), (gain, 6)]
    zones = [(1, 1)] if mask is None else zone(mask, snap=snap)
    return basic + [(x, 6), (y, 6), (1, 1), (z, 4)] + zones + data


def decode(*units, **options):
    if 'ajoc' not in options:
        options.update(direct_objects=True, bind_oamd=True)
    options.setdefault('bind_divergence', True)
    data = b''.join(units)
    with library.ac4_reader(**options) as reader:
        return list(reader.decode(data[i:i+7] for i in range(0, len(data), 7)))


def normalized(routes, level=1):
    norm = math.sqrt(sum(v*v for v in routes.values()))
    return {ch: level*v/norm for ch, v in routes.items()}


def front(d, level=1):
    # TS 103 448 §5.2.4. At screen centre both virtual points feed C.
    angle = math.pi*d/2
    return normalized({0: math.sin(angle), 1: math.sin(angle), 2: 2*math.cos(angle)}, level)


class Divergence(unittest.TestCase):
    def check_routes(self, block, layout, *routes):
        """Compare the double-precision API and each mixed float32 plane to the same reference."""
        index, channels = LAYOUTS[layout]
        self.assertEqual((len(block.object_updates), block.channels), (len(routes), len(routes)))
        for u, route in zip(block.object_updates, routes):
            self.assertTrue(any(block.pcm[u.signal_index::block.channels]))
            if block.lfe_first and u.signal_index == 0:
                continue
            p = ObjectUpdate(u.signal_index, u.sample_offset, u.ramp_samples, u.active,
                             u.gain, u.priority, u.x, u.y, u.z)
            z = Zone(u.zone_mask, u.elevation, u.snap)
            gains = (C.c_double * channels)()
            status = library.call('ac4_divergence_gains', index, C.byref(p), C.byref(z),
                                  u.divergence, gains, channels)
            self.assertEqual(status, ooa.OK)
            for ch, actual in enumerate(gains):
                self.assertAlmostEqual(actual, route.get(ch, 0), delta=2e-14)
        if not library.can_render_adm_allocentric():
            return
        output, = render_objects(library, [block], layout=layout)
        self.assertEqual((output.sample_count, len(output.planes)), (block.frames, channels))
        for ch, plane in enumerate(output.planes):
            sends = [(j, route[ch]) for j, route in enumerate(routes) if ch in route]
            if not sends:
                self.assertFalse(any(plane))
                continue
            for i, actual in enumerate(plane):
                expected = sum(block.pcm[i*block.channels+j]*gain for j, gain in sends)
                self.assertAlmostEqual(actual, expected, delta=1e-8)

    def test_opt_in(self):
        for opts in ({}, dict(direct_objects=True), dict(ajoc='core')):
            with self.assertRaises(ValueError):
                library.ac4_reader(**opts, bind_divergence=True)
        with self.assertRaises(TypeError):
            library.ac4_reader(direct_objects=True, bind_oamd=True, bind_divergence=1)
        fields = timing(0, (0, 0))
        unit = direct(1, 0, 13, properties=fields + point(divergence(0, 3)))
        for zones in (False, True):
            with self.assertRaises(ooa.Error) as error:
                decode(unit, bind_divergence=False, bind_zones=zones)
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']),
                             ('unsupported', 'oamd'))
        # A transmitted value of zero has the same sound as the default.
        default = direct(1, 0, 13, properties=fields + point([(2, 2)]))
        zero = direct(1, 0, 13, properties=fields + point(divergence(2, 1)))
        old, = decode(default, bind_divergence=False)
        new, = decode(zero, bind_zones=True)
        self.assertEqual(old.object_updates, new.object_updates)
        self.assertEqual(old.pcm, new.pcm)
        self.check_routes(new, '5.1', {2: 1})

    def test_screen_gain_and_aliases(self):
        for short, (code, d) in enumerate(((26, .500755), (29, .608529), (32, .704833), (63, 1.))):
            with self.subTest(code=code):
                fields = timing(0, (0, 0)) + point(divergence(0, short), gain=20)
                fields += point(divergence(2, code), gain=20)
                block, = decode(direct(2, 0, 13, properties=fields))
                self.assertEqual([u.divergence for u in block.object_updates], [d, d])
                route = front(d, 10**(-6/20))
                self.check_routes(block, '5.1', route, route)

    def test_reset_and_drain(self):
        def first(data):
            return direct(1, 0, 11, properties=timing(0, (0, 0)) + point(data))

        with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_divergence=True) as reader:
            # The first AU awaits resampling. Reset must discard both its
            # pending output and the state that could supply a predictor.
            pending = first(divergence(0, 3))
            self.assertEqual(reader.push(pending), (len(pending), None))
            for data, status in ((divergence(1), 'corrupt'), (divergence(2, 0), 'unsupported'),
                                 (divergence(3, 1), 'unsupported')):
                reader.reset()
                with self.assertRaises(ooa.Error) as error:
                    reader.push(first(data))
                self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']), (status, 'oamd'))
            reader.reset(epoch=9)
            start = first(divergence(0, 2))
            hold = direct(1, 1, 11, properties=timing(0))
            self.assertEqual(reader.push(start[:2]), (2, None))
            self.assertEqual(reader.push(b''), (0, None))
            a, b = reader.decode([start[2:] + hold])
            self.assertIs(reader.finish(), ooa.END)
        self.assertEqual((a.epoch, a.access_unit, a.start_sample, a.object_updates[0].divergence),
                         (9, 0, 0, .704833))
        self.assertEqual((b.epoch, b.access_unit, b.start_sample, b.object_updates), (9, 1, 400, ()))

    def test_spatial_constraints(self):
        half = math.sqrt(.5)
        # On the left half of the screen, the wall limits separation
        # to [0, 30/62]. The normalized sum points at their midpoint.
        angle = math.pi*15/62
        cases = [('2.0', {}, {0: half, 1: half}),
                 ('5.1', dict(x=15), {0: math.cos(angle), 2: math.sin(angle)}),
                 ('5.1.4', dict(y=62, z=15, mask=4), {0: half, 1: half}),
                 ('7.1', dict(mask=5), {4: half, 5: half}),
                 ('7.1.4', dict(mask=4, snap=True), {2: 1})]
        for layout, options, routes in cases:
            with self.subTest(layout=layout, options=options):
                fields = timing(0, (0, 0)) + point(divergence(0, 3), **options)
                block, = decode(direct(1, 0, 13, properties=fields))
                self.assertEqual(block.object_updates[0].divergence, 1)
                self.check_routes(block, layout, routes)

    def test_three_axes(self):
        # At y=1/2 both rows have equal weight. Only the lower front
        # row has a centre speaker. Normalize across the entire bus.
        d = .464184
        a = math.pi*d/2
        pair = math.sqrt(2)*math.cos(a/2)
        low, high = math.cos(math.pi/5), math.sin(math.pi/5)
        routes = {0: low*math.sin(a), 1: low*math.sin(a), 2: 2*low*math.cos(a),
                  4: low*pair, 5: low*pair, **{i: high*pair for i in range(6, 10)}}
        fields = timing(0, (0, 0)) + point(divergence(2, 25), y=31, z=6)
        block, = decode(direct(1, 0, 13, properties=fields))
        self.check_routes(block, '5.1.4', normalized(routes))

    def test_reuse_across_aus(self):
        # PART_REUSE replaces only the other group. Its first change
        # starts on AU 0's last sample, followed by an AU with no updates.
        other = [(0b0101100, 7)]
        begin = timing(15, (0, 0), (12, 1)) + point(divergence(2, 1), y=62, mask=4)
        begin += other + divergence(0, 3)
        end = timing(0, (0, 0), (6, 0)) + other + divergence(1) + other + [(2, 2)]
        units = [direct(1, i, 11, properties=p) for i, p in enumerate((begin, timing(0), end))]
        for qmf in ((False, True) if capabilities['ac4_direct_qmf'] else (False,)):
            blocks = decode(*units, direct_qmf=qmf)
            self.assertEqual([(b.start_sample, b.frames) for b in blocks], [(0, 400), (400, 400), (800, 401)])
            self.assertEqual([(b.start_sample + u.sample_offset, u.ramp_samples, u.divergence, u.zone_mask)
                              for b in blocks for u in b.object_updates],
                             [(15, 0, 0, 4), (399, 512, 1, 4), (800, 0, 1, 4), (992, 0, 0, 4)])
            if not library.can_render_adm_allocentric():
                continue
            outputs = list(render_objects(library, blocks, layout='5.1'))
            self.assertEqual(len(outputs), len(blocks))
            for b, output in zip(blocks, outputs):
                for i, source in enumerate(b.pcm):
                    t = b.start_sample + i
                    f = max(0, t-398)/513 if t < 800 else float(t < 992)
                    gains = {} if t < 15 else {0: f*math.sqrt(.5), 1: f*math.sqrt(.5), 2: 1-f}
                    for ch, plane in enumerate(output.planes):
                        self.assertAlmostEqual(plane[i], source*gains.get(ch, 0), delta=1e-8)

    def test_ajoc(self):
        if not capabilities['ac4_ajoc_adaptive']:
            self.skipTest('requires A-JOC tables')
        lfe = [(2, 3)]
        down = timing(0, (0, 0)) + lfe + point(divergence(0, 0))
        up = [(1, 2)] + lfe + point(divergence(2, 29)) + point(divergence(0, 3), mask=5)
        unit = packet(1, True, 0, wet=True, dmx=down, umx=up)
        core, = decode(unit, ajoc='adaptive_core')
        full, = decode(unit, ajoc='adaptive')
        self.assertEqual([u.divergence for u in core.object_updates], [0, .500755])
        self.assertEqual([u.divergence for u in full.object_updates], [0, .608529, 1])
        self.check_routes(core, '5.1.4', {3: 1}, front(.500755))
        self.check_routes(full, '5.1.4', {3: 1}, front(.608529), {4: math.sqrt(.5), 5: math.sqrt(.5)})
        fields = timing(0, (0, 0)) + point(divergence(2, 32))
        static = frame(3, 0, objects=1, update_fields=fields)
        for mode in ('objects', 'wet'):
            block, = decode(static, ajoc=mode)
            self.check_routes(block, '5.1.4', front(.704833))


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    from ooa.ac4 import ObjectUpdate, Zone
    from ooa.ac4_scene import render_objects
    from ooa.render import LAYOUTS
    library = ooa.Library(sys.argv[1])
    capabilities = library.capabilities()
    unittest.main(argv=sys.argv[:1])
