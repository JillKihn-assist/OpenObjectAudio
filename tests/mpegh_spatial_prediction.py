# SPDX-License-Identifier: Apache-2.0
"""MPEG-H directional spatial prediction from authored FD codewords to ACN/N3D."""
import sys
import unittest

from fixtures.mpegh_bed import compare
from fixtures.mpegh_directions import n3d
from fixtures.mpegh_fd import N
from fixtures.mpegh_hoa_dynamic import EMPTY, ambient, direction
from fixtures.mpegh_hoa_vectors import REUSE, SCALAR, VectorField
from fixtures.mpegh_oam import roll
from fixtures.mpegh_spatial_prediction import (cancelled, extremes, handoff, maximum, multiple, predicted, regrouped,
                                               reused, summed, switched)
from mpegh_directions import read_nodes
from mpegh_hoa import ear_projection, trimmed
from mpegh_mp4 import packet


def raw(field, *, preroll=False, **options):
    return library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=field.config(preroll), **options)


def resumed(nodes):
    """Use a new target after the vector-only AU has faded out the old one."""
    field, units, expected = switched(nodes)
    units[2]['prediction'] = '11' '0011' '10' '0101'
    new = [(0, 3, 11/16)]
    return field, units, predicted(field, expected, [((), ()), ((), ()), ((), new)])


class SpatialPrediction(unittest.TestCase):
    def check(self, block, order, expected):
        count = (order+1)**2
        self.assertEqual((block.hoa_order, block.hoa_normalization, block.channels), (order, 'n3d', count))
        self.assertEqual((block.sample_rate, block.frames), (48000, len(expected)))
        compare('HOA', block.pcm.tobytes(), expected, speakers=range(count))

    def test_prediction_and_reassignment(self):
        self.assertTrue(library.capabilities()['mpegh_fd_hoa_spatial_prediction'])
        for example in multiple, handoff, maximum, switched:
            field, units, expected = example(nodes)
            with self.subTest(example=example.__name__), raw(field) as reader:
                blocks = list(reader.decode(field.frame(**u) for u in units))
                self.assertEqual(len(blocks), len(units))
                for i, block in enumerate(blocks):
                    self.assertEqual((block.access_unit, block.start_sample, block.independent),
                                     (i, i*N, units[i]['independent']))
                    self.check(block, field.order, expected[i*N:(i+1)*N])
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode(field.frame(**u) for u in units[:2])), blocks[:2])

    def test_prediction_stops_and_resumes_on_ambient_transitions(self):
        field, units, expected = handoff(nodes, interrupted=True)
        with raw(field) as reader:
            blocks = list(reader.decode((field.frame(**u) for u in units), preroll=1))
        self.assertEqual([block.start_sample for block in blocks], [N, 2*N, 3*N, 4*N])
        for i, block in enumerate(blocks, 1):
            self.check(block, 2, expected[i*N:(i+1)*N])

    def test_first_order_one_bit(self):
        # Only the prediction is audible. Direction zero contributes no direct signal.
        field = VectorField(1, -1, 1, num_sources=1, gain_bits=1)
        frames = [field.frame(i == 0, (direction(0),), prediction=f'11{i:02b}10') for i in range(4)]
        endpoints = [()] + [[(0, i, .5)] for i in range(4)]
        base = field.expected([(None,)] * 4)
        expected = predicted(field, base, list(zip(endpoints, endpoints[1:])))
        with raw(field) as reader:
            blocks = list(reader.decode(frames))
        self.assertEqual(len(blocks), 4)
        for i, block in enumerate(blocks):
            self.check(block, 1, expected[i*N:(i+1)*N])

    def test_previous_source_switches_to_vector(self):
        field = VectorField(2, 0, 4, time=7, cosine=True)
        x, y = bytes(range(0, 225, 28)), bytes(range(248, 23, -28))
        # The first direction moves from transport 1 to transport 2.
        # Its preceding prediction fades on transport 1 alongside the vector.
        word = '11' '0011'
        frames = [field.frame(True, (SCALAR, direction(1), direction(900)), vectors=x,
                              prediction=word + '0100' '0011'),
                  field.frame(False, (REUSE, SCALAR, direction(900)), vectors=x+y,
                              prediction=word + '10' '0100')]
        base = field.interpolated([(field.column(x), n3d(*nodes[0]), n3d(*nodes[899])),
                                   (field.column(x), field.column(y), n3d(*nodes[899]))])
        a, b = [(1, 3, 7/16)], [(2, 3, 9/16)]
        expected = predicted(field, base, [((), a), (a, b)])
        with raw(field) as reader:
            first, second = reader.decode(frames)
        self.check(first, 2, expected[:N])
        self.check(second, 2, expected[N:])

    def test_prediction_after_vector_only_au_starts_from_zero(self):
        field, units, expected = resumed(nodes)
        with raw(field) as reader:
            blocks = list(reader.decode(field.frame(**u) for u in units))
        self.assertEqual(len(blocks), 3)
        for i, block in enumerate(blocks):
            self.check(block, 2, expected[i*N:(i+1)*N])

    def test_source_holes_follow_transport_slots(self):
        field, units, expected = regrouped(nodes)
        with raw(field) as reader:
            blocks = list(reader.decode(field.frame(**u) for u in units))
            self.assertEqual(len(blocks), len(units))
            for i, block in enumerate(blocks):
                self.check(block, 3, expected[i*N:(i+1)*N])
            # Entering at AU 2 rebuilds the same endpoints from the new ordinals.
            reader.reset()
            entry = [field.frame(**dict(u, independent=i == 0)) for i, u in enumerate(units[2:])]
            later = list(reader.decode(entry))
        moved = predicted(field, field.expected([(n3d(*nodes[0]), n3d(*nodes[449]), n3d(*nodes[699]),
                                                  n3d(*nodes[899]))]), [((), [(3, 2, 11/16), (1, 5, 3/16),
                                                                               (2, 11, 7/16)])])
        self.assertEqual(len(later), len(entry))
        self.check(later[0], 3, moved)
        for block, i in zip(later[1:], (3, 4)):
            self.check(block, 3, expected[i*N:(i+1)*N])

    def test_reused_source_slot_starts_from_zero(self):
        for slot in 'ambient', 'empty':
            field, units, expected = reused(nodes, slot)
            with self.subTest(slot=slot), raw(field) as reader:
                blocks = list(reader.decode(field.frame(**u) for u in units))
                self.assertEqual(len(blocks), len(units))
                for i, block in enumerate(blocks):
                    self.check(block, 2, expected[i*N:(i+1)*N])

    def test_signed_gain_codes(self):
        # Codes with the top bit set are negative two's complement values.
        for example in extremes, cancelled, summed:
            field, units, expected = example(nodes)
            with self.subTest(example=example.__name__), raw(field) as reader:
                blocks = list(reader.decode(field.frame(**u) for u in units))
                self.assertEqual(len(blocks), len(units))
                for i, block in enumerate(blocks):
                    self.check(block, field.order, expected[i*N:(i+1)*N])
                if example is cancelled:
                    # Opposite one-bit gains on one source leave exact silence.
                    for i in (0, 4):
                        self.assertFalse(any(blocks[i].pcm))
                        self.assertTrue(any(blocks[i+1 if i == 0 else i-1].pcm))
                # Enter at AU 1 so every sequence has a following AU. Only
                # the entry AU loses the old prediction and MDCT overlap.
                reader.reset()
                later = list(reader.decode(field.frame(**dict(u, independent=i == 0))
                                           for i, u in enumerate(units[1:])))
                self.assertEqual([b.pcm for b in later[1:]], [b.pcm for b in blocks[2:]])

    def test_signed_gains_after_source_holes(self):
        # Two three-bit gains follow four source entries. Target 0 skips
        # its first entry. Target 3 uses the slot whose direct column is zero.
        field = VectorField(1, -1, 2, num_sources=2, gain_bits=3)
        slots = direction(1), direction(0)
        word = '10' '1001' '00' '01' '10' '00' '100' '010'
        base = field.expected([(n3d(*nodes[0]), None)])
        expected = predicted(field, base, [((), [(0, 0, -7/8), (1, 3, 5/8)])])
        with raw(field) as reader:
            block, = reader.decode([field.frame(True, slots, prediction=word)])
        self.check(block, 1, expected)

    def test_signed_gain_speakers(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        for example, layouts in ((extremes, (('5.1.4', 'five_one_four'), ('7.1.4', 'seven_one_four'))),
                                 (summed, (('2.0', 'stereo'), ('5.1', 'five_one'), ('7.1.4', 'seven_one_four'))),
                                 (cancelled, (('7.1.4', None),))):
            field, units, expected = example(nodes)
            with raw(field, epoch=7) as reader:
                frames = [b.scene() for b in reader.decode(field.frame(**u) for u in units)]
            for layout, name in layouts:
                with self.subTest(example=example.__name__, layout=layout), \
                        library.renderer(layout, sample_rate=48000, epoch=7) as renderer:
                    outputs = [renderer.process(frame) for frame in frames]
                    if name is None:
                        for i in (0, 4):
                            self.assertFalse(any(any(plane) for plane in outputs[i].planes))
                        self.assertTrue(any(any(plane) for plane in outputs[1].planes))
                        continue
                    matrix = ear_projection(name, field.order)
                    worst = 0.
                    for au, output in enumerate(outputs):
                        self.assertEqual((output.start_sample, output.sample_count), (au*N, N))
                        rows = expected[au*N:(au+1)*N]
                        for ch, plane in enumerate(output.planes):
                            if ch == 3 and layout != '2.0':
                                self.assertFalse(any(plane))
                                continue
                            for sample, row in zip(plane, rows):
                                worst = max(worst, abs(sample - sum(g*x for g, x in zip(matrix[ch], row))))
                    self.assertLess(worst, 2e-6)

    def test_ambient_and_empty_remove_source(self):
        field = VectorField(2, 0, 2, diff=1)
        begin = field.frame(True, (direction(1),), prediction='11' '0011' '10' '0011')
        for slot, route in ((ambient('00', 1), 1), (EMPTY, None)):
            end = field.frame(False, (slot,), refresh=True)
            expected = field.expected([(n3d(*nodes[0]),), (route,)])[N:]
            with self.subTest(slot=slot), raw(field) as reader:
                _, active = reader.decode([begin, end])
                self.check(active, 2, expected)

    def test_preroll_and_trim(self):
        field, units, expected = multiple(nodes)
        hidden = field.frame(**units[0], prefix='0')
        first = dict(units[1], independent=True)
        following = field.frame(**units[2], prefix='0')
        with raw(field, preroll=True) as reader:
            a, b = reader.decode([field.frame(**first, prefix=roll(hidden)), following])
            self.assertEqual((a.preroll_count, a.start_sample, b.start_sample), (1, 0, N))
            self.check(a, 3, expected[N:2*N])
            self.check(b, 3, expected[2*N:3*N])
            # Continuous playback keeps the real predecessor even when
            # the embedded preroll carries a different prediction state.
            reader.reset()
            other = field.frame(True, units[0]['slots'], prefix='0')
            _, audible = reader.decode([hidden, field.frame(**first, prefix=roll(other))])
            self.check(audible, 3, expected[N:2*N])

        frames = [field.frame(**u) for u in units[:3]]
        stream = trimmed(N, 79, field.config(), frames[:2]) + packet(2, frames[2])
        with library.mpegh_reader(hoa=True) as reader:
            hidden, a, b = reader.decode(stream[i:i+1] for i in range(len(stream)))
        self.assertEqual((hidden.frames, a.start_sample, a.trim_end, b.start_sample), (0, 0, 79, N-79))
        self.check(a, 3, expected[N:2*N-79])
        self.check(b, 3, expected[2*N:3*N])

    def test_diagnostics_and_reset(self):
        slots = direction(1), direction(900)
        field = VectorField(2, 0, 3)
        for status, config, word in (
                ('corrupt', field, '11' '1001' '0100' '0001'),  # Node 9 is outside the nine-node grid.
                ('corrupt', VectorField(3, 0, 3), '11' '01' '1100' '1100' '0100' '0001'),  # Repeated node.
                ('corrupt', field, '11' '0001' '1100' '0001'),  # Only two direction ordinals.
                ('corrupt', VectorField(2, 0, 3, gain_bits=16), '11' '0001' '0110' + '0'*24)):
            # Start with a strong prediction on node zero. After the error
            # and reset, the same slots must play without its fade-out.
            mask = '1'.ljust((config.order+1)**2, '0')
            sources = '01' + '00'*(config.num_sources-1)
            gain = '0' + '1'*(config.gain_bits-1)
            first = config.frame(True, slots, prediction='10' + mask + sources + gain)
            bad = config.frame(False, slots, prediction=word)
            with self.subTest(field=config, word=word), raw(config) as reader:
                with self.assertRaises(ooa.Error) as error:
                    list(reader.decode([first, bad]))
                self.assertEqual(error.exception.status_name, status)
                d = error.exception.diagnostic
                self.assertEqual((d['access_unit'], d['byte'], d['sample']), (1, len(first), N))
                reader.reset()
                active, = reader.decode([config.frame(True, slots)])
                self.check(active, config.order, config.expected([(n3d(*nodes[0]), n3d(*nodes[899]))]))


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    nodes = read_nodes(sys.argv[3])
    unittest.main(argv=sys.argv[:1])
