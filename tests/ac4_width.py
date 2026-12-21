# SPDX-License-Identifier: Apache-2.0
"""AC-4 object width from encoded metadata through loudspeaker PCM."""
import argparse
import ctypes as C
import math
import sys
import unittest

from ac4_ajoc_cli import frame
from ac4_direct_qmf import direct
from ac4_divergence import divergence, point
from ac4_precision import move
from fixtures.ac4_adaptive import packet, timing
from fixtures.ac4_hfr import RATES
from fixtures.ac4_presentation_hfr import IDS, INDEX, packets
from fixtures.ac4_width import EAR, OTHER_ONLY, STEREO, XYZ, width, width_frame


DIRECT = dict(direct_objects=True, bind_oamd=True)


def size(codes):
    return tuple(v/31 for v in codes)


def target(code, div=None, **kwargs):
    return point(width(code, div), x=19, y=12, z=7, **kwargs)


def decode(*units, **options):
    if 'ajoc' not in options:
        options.update(DIRECT)
    raw = b''.join(units)
    with library.ac4_reader(**options, bind_width=True) as reader:
        return list(reader.decode(raw[i:i+7] for i in range(0, len(raw), 7)))


class ObjectWidth(unittest.TestCase):
    def check_mix(self, block, *routes, layout='5.1.4'):
        # Compare a single instant through the double-precision C panner
        # and every sample through the Python mixer's float32 path.
        index, channels = LAYOUTS[layout]
        self.assertEqual((len(block.object_updates), block.channels), (len(routes), len(routes)))
        for i, u in enumerate(block.object_updates):
            self.assertEqual((u.signal_index, u.sample_offset, u.ramp_samples), (i, 0, 0))
            self.assertTrue(any(block.pcm[i::block.channels]))
            if block.lfe_first and i == 0:
                continue
            p = ObjectUpdate(i, 0, 0, u.active, u.gain, u.priority, u.x, u.y, u.z)
            zone = Zone(u.zone_mask, u.elevation, u.snap)
            extent = Width(*u.width)
            gains = (C.c_double * channels)()
            status = library.call('ac4_width_gains', index, C.byref(p), C.byref(zone),
                                  u.divergence, C.byref(extent), gains, channels)
            self.assertEqual(status, ooa.OK)
            for ch, actual in enumerate(gains):
                self.assertAlmostEqual(actual, routes[i][ch], delta=2e-11)
        if not library.can_render_adm_allocentric():
            return
        output, = render_objects(library, [block], layout=layout)
        self.assertEqual((output.sample_count, len(output.planes)), (block.frames, channels))
        for ch, plane in enumerate(output.planes):
            if not any(r[ch] for r in routes):
                self.assertFalse(any(plane))
                continue
            for t, sample in enumerate(plane):
                terms = [r[ch]*block.pcm[t*block.channels+i] for i, r in enumerate(routes)]
                self.assertAlmostEqual(sample, sum(terms), delta=3e-7*sum(map(abs, terms)) + 1e-12)

    def test_opt_in_and_defaults(self):
        for options in ({}, dict(direct_objects=True), dict(ajoc='core')):
            with self.assertRaises(ValueError):
                library.ac4_reader(**options, bind_width=True)
        with self.assertRaises(TypeError):
            library.ac4_reader(**DIRECT, bind_width=1)
        with library.ac4_reader(**DIRECT, bind_divergence=True) as reader:
            with self.assertRaises(ooa.Error) as failure:
                reader.push(width_frame())
            self.assertEqual((failure.exception.status_name, failure.exception.diagnostic['stage']),
                             ('unsupported', 'oamd'))
            reader.reset()
            default, = reader.decode([direct(1, 0, 13, properties=timing(0, (0, 0)) + point([(2, 2)]))])
        zero, = decode(direct(1, 0, 13, properties=timing(0, (0, 0)) + point(width(0))))
        self.assertEqual(zero.object_updates, default.object_updates)
        self.assertEqual(zero.pcm, default.pcm)
        self.check_mix(zero, (0, 0, 1, 0, 0, 0, 0, 0, 0, 0))

    def test_values_and_axes(self):
        for codes, gains in EAR.items():
            with self.subTest(codes=codes):
                fields = timing(0, (0, 0))
                block, = decode(direct(1, 0, 13, properties=fields + target(codes)))
                self.assertEqual(block.object_updates[0].width, size(codes))
                self.check_mix(block, gains)
                if codes[0] == codes[1] == codes[2]:
                    radial, = decode(direct(1, 0, 13, properties=fields + target(codes[0])))
                    self.assertEqual(radial.object_updates, block.object_updates)
                    self.assertEqual(radial.pcm, block.pcm)

    def test_screen_divergence_and_snap(self):
        # Only L, R, C remain. Project both points in EAR at x=-12/31
        # +/- .608529 and normalize their sum. Snap takes the original
        # centre-nearest point and bypasses both spreading operations.
        for snap, front in ((False, (.647769434076, .276528504401, .709877980029)),
                            (True, (0, 0, 1))):
            fields = timing(0, (0, 0)) + target(XYZ, 1, mask=4, snap=snap, gain=20)
            block, = decode(direct(1, 0, 13, properties=fields))
            u, = block.object_updates
            self.assertEqual((u.width, u.divergence, u.zone_mask, u.snap), (size(XYZ), .608529, 4, snap))
            self.check_mix(block, tuple(10**(-6/20)*v for v in front) + (0,)*7)

    def test_single_vertical_plane(self):
        # Both masks retain just L, R, C, Tfl and Tfr. ITU IAR
        # allo_extent uses three sizes for the exponent but two
        # varying coordinates for the inside/boundary crossfade.
        for layout, mask, div, row, upper in (
                ('5.1.2-top-front', 1, None, (.000000229324, .612585468393, .584565122927),
                 (.198315677113, .493653272229)),
                ('7.1.4', 6, 0, (.000000339557, .570995591701, .542963516808),
                 (.227481835204, .572194607040))):
            with self.subTest(layout=layout):
                fields = timing(0, (0, 0)) + point(width((0, 0, 31), div), x=47, y=16, z=14, mask=mask)
                block, = decode(direct(1, 0, 13, properties=fields))
                route = row + (0,)*3 + upper if mask == 1 else row + (0,)*5 + upper + (0, 0)
                self.check_mix(block, route, layout=layout)

    def test_other_reuse_and_precision(self):
        # Changing only position, including a fifth-step correction,
        # preserves width. A fresh group with only divergence clears it.
        a = timing(0, (0, 0), (1, 0)) + target(XYZ, 0) + move(1, 0, -1, (0, None, None))
        b = timing(0, (0, 0), (1, 0)) + [(6, 4)] + OTHER_ONLY + divergence(1)
        first, second = decode(direct(1, 0, 13, properties=a), direct(1, 1, 13, properties=b))
        updates = first.object_updates + second.object_updates
        self.assertEqual([u.width for u in updates], [size(XYZ)]*3 + [(0, 0, 0)])
        self.assertEqual([u.x for u in updates], [19/62] + [101/310]*3)
        self.assertEqual([u.divergence for u in updates], [.500755]*4)

    def test_interrupted_ramp(self):
        # Switch width one sample before the first AU ends. AU 1
        # continues the ramp, AU 2 interrupts it with the point default.
        head = timing(15, (0, 0), (12, 1)) + target(23) + OTHER_ONLY + width(XYZ)
        clear = timing(0, (0, 0)) + OTHER_ONLY + [(2, 2)]
        units = [direct(1, n, INDEX, properties=f) for n, f in enumerate((head, timing(0), clear))]
        for qmf in ((False, True) if library.capabilities()['ac4_direct_qmf'] else (False,)):
            blocks = decode(*units, direct_qmf=qmf)
            self.assertEqual([(b.start_sample + u.sample_offset, u.ramp_samples, u.width)
                              for b in blocks for u in b.object_updates],
                             [(15, 0, size((23,)*3)), (399, 512, size(XYZ)), (800, 0, (0, 0, 0))])
            if not library.can_render_adm_allocentric():
                continue
            audio = list(render_objects(library, blocks, layout='2.0'))
            self.assertEqual([a.sample_count for a in audio], [400, 400, 401])
            angle = math.pi*19/124
            for b, out in zip(blocks, audio):
                for ch, plane in enumerate(out.planes):
                    start, end = STEREO[23, 23, 23][ch], STEREO[XYZ][ch]
                    for i, sample in enumerate(plane):
                        t = b.start_sample + i
                        gain = start + (end-start)*max(0, t-398)/513
                        if t < 15:
                            gain = 0
                        if t >= 800:
                            gain = (math.cos(angle), math.sin(angle))[ch]
                        self.assertAlmostEqual(sample, gain*b.pcm[i], delta=2e-8)

    def test_playback_fragment_ownership(self):
        # Four ordinary AUs queue up while a second program assembles
        # a single four-piece AU. Each queued block owns its width data.
        a = [direct(1, i, INDEX, properties=timing(0, (0, 0)) +
                    (OTHER_ONLY + width(i+1) if i else target(1))) for i in range(12)]
        b = [direct(1, i, RATES[INDEX, 4], properties=timing(0, (0, 0)) +
                    ([(6, 4)] if i else target(XYZ))) for i in range(3)]
        modes = {k: dict(**DIRECT, bind_width=True, hfr=True) for k in IDS}
        with library.ac4_playback(modes) as playback:
            stream = playback.decode(packets((a, b), (1, 4)))
            intervals = []
            for key in (IDS[0], IDS[1], IDS[0]):
                playback.select(key)
                intervals.append(next(stream))
            self.assertEqual(list(stream), [])
        self.assertEqual([len(x.selected) for x in intervals], [4, 1, 4])
        short = [block for x in intervals for block in x.programs[IDS[0]]]
        self.assertEqual([b.object_updates[0].width for b in short], [size((i,)*3) for i in range(1, 13)])
        for i, interval in enumerate(intervals):
            long, = interval.programs[IDS[1]]
            self.assertEqual((long.access_unit, long.start_sample, long.frames, long.rate_fraction),
                             (4*i, interval.start_sample, interval.frames, 4))
            self.assertEqual(long.object_updates[0].width, size(XYZ))

    def test_ajoc(self):
        if not args.objects:
            self.skipTest('requires A-JOC tables')
        # The same timing applies to both schedules, but widths belong
        # to their respective objects. LFE has no rendering fields.
        lfe = [(2, 3)]
        down = timing(0, (0, 0)) + lfe + target(23)
        up = [(1, 2)] + lfe + target(XYZ) + target((0, 0, 31))
        unit = packet(1, True, 0, wet=True, dmx=down, umx=up)
        for mode, codes in (('adaptive_core', [(23,)*3]), ('adaptive', [XYZ, (0, 0, 31)])):
            block, = decode(unit, ajoc=mode)
            self.assertTrue(block.lfe_first)
            self.assertEqual([u.width for u in block.object_updates], [(0, 0, 0), *map(size, codes)])
            self.check_mix(block, (0, 0, 0, 1, 0, 0, 0, 0, 0, 0), *(EAR[c] for c in codes))
        static = frame(3, 0, objects=1, update_fields=timing(0, (0, 0)) + target(XYZ))
        for mode in ('objects', 'wet'):
            block, = decode(static, ajoc=mode)
            self.check_mix(block, EAR[XYZ])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library')
    parser.add_argument('python_dir')
    parser.add_argument('--objects', action='store_true')
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa
    from ooa.ac4 import ObjectUpdate, Width, Zone
    from ooa.ac4_scene import render_objects
    from ooa.render import LAYOUTS
    library = ooa.Library(args.library)
    unittest.main(argv=sys.argv[:1])
