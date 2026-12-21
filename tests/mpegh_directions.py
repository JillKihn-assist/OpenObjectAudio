# SPDX-License-Identifier: Apache-2.0
"""MPEG-H directional HOA from authored FD spectra to ACN/N3D and speakers."""
from array import array
from dataclasses import replace
from hashlib import sha256
import json
from math import pi, sin
from pathlib import Path
import sys
import unittest

from coded_mp4_fixture import box
from fixtures.mpegh_bed import compare
from fixtures.mpegh_directions import Field, n3d
from fixtures.mpegh_fd import N, align, bits
from fixtures.mpegh_hoa_dynamic import EMPTY, HOLD, RELEASE, VariableField, ambient, direction
from fixtures.mpegh_hoa_vectors import NEW, REUSE, SCALAR, VectorField, alternating
from fixtures.mpegh_oam import roll
from fixtures.mpegh_spatial_prediction import multiple
from mpegh_bed import mhas
from mpegh_fd_cli import MOVIE
from mpegh_hoa import PROFILE, check_repeated_edits, ear_projection, trimmed
from mpegh_mp4 import SYNC, packet, wrap
from mpegh_oam import ObjectFile


def read_nodes(path):
    data = Path(path).read_bytes()
    pin = Path(__file__).resolve().parents[1] / 'third_party/mpegh-hoa/pinned.json'
    if sha256(data).hexdigest() != json.loads(pin.read_text(encoding='utf-8'))['source_sha256']:
        raise ValueError('expected the original Fliege–Maier 900.txt')
    # The fourth column is the cubature weight. Direction synthesis uses unit vectors.
    return [tuple(map(float, line.split()[:3])) for line in data.splitlines()]


def raw(config):
    return library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=config)


def preroll():
    field = Field(3, 1, 7)
    prior, first, second = (0, (1, 0, 900)), (0, (900, 27, 1)), (1, (0, 90, 214))
    hidden = field.au(*prior, prefix='0')
    frames = field.au(*first, prefix=roll(hidden)), field.au(*second, prefix='0')
    pcm = field.reference(nodes, (prior, first, second))[N:]
    return field.config(preroll=True), frames, pcm


def reassigned():
    # Two-bit additional indices are relative to the fixed W. The same
    # transition bit releases an active ACN or introduces a new index.
    field = VariableField(2, 0, 4)
    slots = [(ambient('10', 1), ambient('00', 0), EMPTY),
             (HOLD, RELEASE, ambient('01')),
             (RELEASE, EMPTY, HOLD),
             (ambient('00'), direction(900), RELEASE),
             (HOLD, EMPTY, ambient('10')),
             (HOLD, direction(1), HOLD)]
    routes = [(3, 1, None), (3, 1, 2), (3, None, 2),
              (1, n3d(*nodes[899]), 2), (1, None, 3), (1, n3d(*nodes[0]), 3)]
    frames = [field.frame(i == 0, row) for i, row in enumerate(slots)]
    return field.config(level=11, diff=1), frames, field.expected(routes)


class Directions(unittest.TestCase):
    def check(self, block, order, expected):
        count = (order+1)**2
        self.assertEqual((block.hoa_order, block.hoa_normalization, block.channels), (order, 'n3d', count))
        self.assertEqual((block.bed_channels, block.object_count, block.speakers), (0, 0, ()))
        self.assertEqual((block.sample_rate, block.frames), (48000, len(expected)))
        compare('HOA', block.pcm.tobytes(), expected, speakers=range(count))

    def test_ambient_order_and_stride(self):
        self.assertTrue(library.capabilities()['mpegh_fd_hoa_directions'])
        # Vary LC limits and the ratio of transport slots to output components.
        for order, minimum, count, level in ((1, 0, 2, 11), (1, 0, 4, 11),
                                              (2, 0, 5, 11), (2, 1, 5, 11), (2, 1, 9, 12),
                                              (3, 0, 2, 12), (3, 1, 9, 12), (3, 2, 12, 13),
                                              (3, 2, 16, 14)):
            field = Field(order, minimum, count)
            d = count - (minimum+1)**2
            frames = (0, tuple(range(1, d+1))), (1, tuple(range(901-d, 901)))
            expected = field.reference(nodes, frames)
            with self.subTest(field=field, level=level), raw(field.config(level=level)) as reader:
                a, b = reader.decode(field.au(*frame) for frame in frames)
                self.assertEqual((a.independent, b.independent, b.start_sample), (True, False, N))
                self.check(a, order, expected[:N])
                self.check(b, order, expected[N:])

    def test_all_directions_across_independent_entries(self):
        # Fifteen distinct MDCT lines plus one ambient slot. Independent
        # access units replace exponents but retain the last grid direction.
        field = Field(3, 0, 16)
        frames = [(0, tuple(range(i, i+15))) for i in range(1, 901, 15)]
        expected = field.reference(nodes, frames)
        with raw(field.config()) as reader:
            blocks = list(reader.decode(field.au(*frame) for frame in frames))
        self.assertEqual(len(blocks), 60)
        for i, block in enumerate(blocks):
            self.assertEqual((block.access_unit, block.start_sample), (i, i*N))
            self.check(block, 3, expected[i*N:(i+1)*N])

    def test_zero_and_reset(self):
        field = Field(2, 0, 5)
        frames = [(0, (1, 0, 900, 211)), (1, (0, 0, 1, 211)),
                  (0, (0, 840, 11, 0)), (1, (900, 800, 0, 0))]
        expected = field.reference(nodes, frames)
        aus = [field.au(*frame) for frame in frames]
        with raw(field.config(level=11)) as reader:
            blocks = list(reader.decode(aus))
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(aus[:1])), blocks[:1])
        self.assertEqual(len(blocks), len(frames))
        for i, block in enumerate(blocks):
            self.check(block, 2, expected[i*N:(i+1)*N])

    def test_absolute_gains_with_dependent_spectra(self):
        # An absolute HOA gain update keeps the preceding direction and
        # the FD overlap for the complete 1024-sample transition.
        field = Field(2, 1, 6)
        a, b = (0, (1, 900)), (1, (731, 77))
        absolute = field.payload(*b, absolute=True)
        expected = field.reference(nodes, (a, b), refresh=(1,))
        with raw(field.config()) as reader:
            _, second = reader.decode([field.au(*a), field.au(*b, payload=absolute)])
        self.check(second, 2, expected[N:])

    def test_embedded_preroll(self):
        config, frames, expected = preroll()
        with raw(config) as reader:
            a, b = reader.decode(frames)
        self.assertEqual((a.preroll_count, b.preroll_count, b.start_sample), (1, 0, N))
        self.check(a, 3, expected[:N])
        self.check(b, 3, expected[N:])

    def test_ambient_reassignment(self):
        config, frames, expected = reassigned()
        with raw(config) as reader:
            blocks = list(reader.decode(frames))
            self.assertEqual(len(blocks), len(frames))
            for i, block in enumerate(blocks):
                self.assertEqual((block.access_unit, block.start_sample, block.independent), (i, i*N, not i))
                self.check(block, 2, expected[i*N:(i+1)*N])
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(frames, preroll=2)), blocks[2:])
        data = trimmed(N, 79, config, frames[:2])
        with library.mpegh_reader(hoa=True) as reader:
            hidden, active = reader.decode(data[i:i+1] for i in range(len(data)))
            self.assertEqual((hidden.frames, active.start_sample, active.trim_end), (0, 0, 79))
            self.check(active, 2, expected[N:2*N-79])

    def test_ambient_limits_and_preroll(self):
        # Highest legal ACN at each third-order configuration. The second
        # slot changes from a direction to an ACN, then to a different
        # direction. Re-entering a direction uses its entire new column.
        for minimum, diff, last, encoded in ((0, 1, 3, '10'), (0, 2, 8, '111'), (1, 1, 8, '100')):
            first = (minimum+1)**2
            field = VariableField(3, minimum, first+2)
            zero = '0' * len(encoded)
            prior = field.frame(True, (direction(900), direction(27)), prefix='0')
            a = field.frame(True, (ambient(encoded, 2), ambient(zero, 1)), prefix=roll(prior))
            b = field.frame(False, (ambient(zero), direction(1)), prefix='0')
            c = field.frame(False, (ambient(encoded, 0), EMPTY), prefix='0', refresh=True)
            routes = [(n3d(*nodes[899]), n3d(*nodes[26])), (last, first),
                      (first, n3d(*nodes[0])), (last, None)]
            expected = field.expected(routes)
            cfg = field.config(diff=diff, preroll=True)
            with self.subTest(minimum=minimum, diff=diff), raw(cfg) as reader:
                blocks = list(reader.decode([a, b, c]))
                self.assertEqual([x.preroll_count for x in blocks], [1, 0, 0])
                for i, block in enumerate(blocks, 1):
                    self.check(block, 3, expected[i*N:(i+1)*N])

    def test_ambient_transition_bits(self):
        # On AU 1 the first slot copies the last transmitted ACN and the
        # second receives a new one. These 16 bits end with a gain flag.
        field = VariableField(3, 0, 3)
        slots = [(ambient('111', 2), ambient('001', 2)), (HOLD, ambient('000')),
                 (RELEASE, HOLD), (direction(900), RELEASE), (ambient('001'), ambient('111'))]
        expected = field.expected([(8, 2), (8, 1), (8, 1), (n3d(*nodes[899]), 1), (2, 8)])
        with raw(field.config(diff=2)) as reader:
            blocks = list(reader.decode(field.frame(i == 0, row) for i, row in enumerate(slots)))
        self.assertEqual(len(blocks), len(slots))
        for i, block in enumerate(blocks):
            self.check(block, 3, expected[i*N:(i+1)*N])

    def test_empty_and_zero_direction(self):
        # Zero retains the preceding direction, an empty slot discards
        # it. Both transports keep their spectral and gain histories.
        field = VariableField(2, 0, 3)
        slots = [(direction(1), direction(900)), (EMPTY, direction(0)), (direction(27), EMPTY)]
        expected = field.expected([(n3d(*nodes[0]), n3d(*nodes[899])),
                                   (None, n3d(*nodes[899])), (n3d(*nodes[26]), None)])
        with raw(field.config()) as reader:
            blocks = list(reader.decode(field.frame(i == 0, row) for i, row in enumerate(slots)))
        self.assertEqual(len(blocks), 3)
        for i, block in enumerate(blocks):
            self.check(block, 2, expected[i*N:(i+1)*N])

    def test_invalid_ambient_state(self):
        field = VariableField(3, 1, 6)
        initial = field.frame(True, (ambient('000', 2), EMPTY))
        pair = (ambient('100'), ambient('001'))
        valid = field.frame(False, pair)
        expected = field.expected([(4, None), (8, 5)])[N:]
        for status, bad in (
                ('corrupt', field.frame(True, (ambient('000', 0), ambient('001', 3)))),
                ('corrupt', field.frame(True, (ambient('000', 0), ambient('101', 1)))),
                ('corrupt', field.frame(False, (ambient('101'), EMPTY))),
                ('corrupt', field.frame(False, (ambient('100'), HOLD))),  # No previous ACN.
                ('corrupt', field.frame(False, pair, suffix=b'\0')),
                ('unsupported', field.frame(False, (ambient('100'), ambient('100'))))):
            with self.subTest(frame=bad.hex()), raw(field.config(diff=1)) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    list(reader.decode([initial, bad]))
                self.assertEqual(failed.exception.status_name, status)
                d = failed.exception.diagnostic
                self.assertEqual((d['access_unit'], d['sample'], d['byte']), (1, N, len(initial)))
                reader.reset()
                _, active = reader.decode([initial, valid])
                self.check(active, 3, expected)
        with self.assertRaises(ooa.Error) as failed:
            raw(field.config(diff=3))
        self.assertEqual(failed.exception.status_name, 'corrupt')

    def test_hidden_au_and_speakers(self):
        field = Field(3, 1, 8)
        frames = (0, (900, 1, 19, 0)), (1, (1, 89, 0, 237))
        data = trimmed(N, 73, field.config(), tuple(field.au(*frame) for frame in frames))
        expected = field.reference(nodes, frames)[N:-73]
        with library.mpegh_reader(hoa=True, epoch=7) as reader:
            hidden, active = reader.decode(data[i:i+1] for i in range(len(data)))
        self.assertIsNone(hidden.scene())
        self.assertEqual((hidden.trim_start, active.start_sample, active.trim_end), (N, 0, 73))
        self.check(active, 3, expected)
        if not library.capabilities()['scene_render']:
            return
        scene = active.scene()
        # The EAR fixture omits 7.1. Reflect the analytic field in the
        # median plane (negate sine components) and swap each speaker pair.
        signs = [(-1 if m < 0 else 1) for n in range(4) for m in range(-n, n+1)]
        mirror = tuple(array('f', (s*x for x in col)) for s, col in zip(signs, zip(*expected)))
        with library.renderer('7.1', sample_rate=48000, epoch=7) as renderer:
            reflected = renderer.process(replace(scene, planes=mirror))
        pairs = (1, 0, 2, 3, 5, 4, 7, 6)
        for layout, channels, name in (('2.0', 2, 'stereo'), ('5.1', 6, 'five_one'), ('7.1', 8, None),
                                       ('5.1.4', 10, 'five_one_four'), ('7.1.4', 12, 'seven_one_four')):
            matrix = ear_projection(name, 3) if name else None
            with self.subTest(layout=layout), library.renderer(layout, sample_rate=48000, epoch=7) as renderer:
                output = renderer.process(scene)
                self.assertEqual((output.start_sample, output.sample_count, output.delay_samples),
                                 (0, N-73, 0))
                self.assertEqual(len(output.planes), channels)
                for ch, plane in enumerate(output.planes):
                    if ch == 3:
                        self.assertFalse(any(plane))
                    else:
                        self.assertGreater(max(map(abs, plane)), 1e-4)
                    for i, sample in enumerate(plane):
                        value = (sum(g*x for g, x in zip(matrix[ch], expected[i])) if matrix
                                 else reflected.planes[pairs[ch]][i])
                        self.assertAlmostEqual(sample, value, delta=1e-6)
                self.assertIsNone(renderer.drain())

    def test_scalar_vector_and_direction(self):
        field = VectorField(2, 0, 3, length=2, time=7, cosine=True)
        a, b = bytes(range(0, 256, 32)), bytes(range(255, 0, -32))
        first = field.frame(True, (SCALAR, direction(900)), vectors=a)
        second = field.frame(False, (REUSE, direction(1)), vectors=b)
        expected = field.interpolated([(field.column(a), n3d(*nodes[899])),
                                       (field.column(b), n3d(*nodes[0]))])
        with raw(field.config()) as reader:
            blocks = list(reader.decode([first, second]))
        self.assertEqual(len(blocks), 2)
        for i, block in enumerate(blocks):
            self.check(block, 2, expected[i*N:(i+1)*N])
        # A direction does not establish a scalar header on the same slot.
        with raw(field.config()) as reader, self.assertRaises(ooa.Error) as error:
            reader.push(first)
            reader.push(field.frame(False, (EMPTY, REUSE), vectors=b))
        self.assertEqual(error.exception.status_name, 'corrupt')

    def test_same_slot_direction_and_vector(self):
        for t in range(8):
            for cosine in (False, True):
                field = VectorField(2, 0, 2, length=t % 3, time=t, cosine=cosine)
                words = bytes(range(20, 29 if not field.length else 28))
                targets = [(900,), (words,), (1,), (words[::-1],)]
                frames, expected = alternating(field, nodes, targets)
                with self.subTest(field=field), raw(field.config()) as reader:
                    blocks = list(reader.decode(frames))
                    self.assertEqual(len(blocks), 4)
                    for i, block in enumerate(blocks):
                        self.check(block, 2, expected[i*N:(i+1)*N])

    def test_opposite_switches_and_preroll(self):
        field = VectorField(3, 1, 6, length=1, time=2)
        a, b = bytes(range(12)), bytes(range(244, 256))
        targets = [(a, 13), (900, b), (b, 0), (0, a)]
        frames, expected = alternating(field, nodes, targets, preroll=True)
        with raw(field.config(preroll=True)) as reader:
            blocks = list(reader.decode(frames))
            self.assertEqual([b.preroll_count for b in blocks], [1, 0, 0])
            for i, block in enumerate(blocks):
                self.assertEqual(block.start_sample, i*N)
                self.check(block, 3, expected[i*N:(i+1)*N])
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(frames, preroll=1)), blocks[1:])

    def test_zero_direction_before_vector(self):
        # The nonzero column is audible on the zero-ID frame, but the
        # subsequent incoming vector starts from zero on this same slot.
        field = VectorField(1, -1, 1, time=3)
        words = bytes((128, 192, 128, 128))
        frames = [field.frame(True, (direction(1),)), field.frame(False, (direction(0),)),
                  field.frame(False, (SCALAR,), vectors=words)]
        expected = field.expected([(n3d(*nodes[0]),)]*2 + [(field.column(words),)])
        for i, w in enumerate(field.weights()):
            expected[2*N+i] = tuple(w*x for x in expected[2*N+i])
        with raw(field.config()) as reader:
            blocks = list(reader.decode(frames))
        self.assertEqual(len(blocks), len(frames))
        for i, block in enumerate(blocks):
            self.check(block, 1, expected[i*N:(i+1)*N])

    def test_switch_with_ambient_handoff(self):
        # ACN 3 enters ambience on the vector-to-direction transition,
        # then leaves it while the same slot returns to a scalar vector.
        field = VectorField(2, 0, 3, length=1, diff=1)
        words = bytes(range(120, 128))
        first = field.frame(True, (NEW, EMPTY), vectors=words)
        second = field.frame(False, (direction(900), ambient('10', 1)), refresh=True)
        third = field.frame(False, (SCALAR, RELEASE), vectors=words)
        data = trimmed(N, 29, field.config(), (first, second)) + packet(2, third)
        expected = field.expected([(None, None), (None, 3), (None, 3)])
        vector, grid = field.column(words), n3d(*nodes[899])
        signal = field.dry(0, [(0, ())]*3)
        for i, v in enumerate(field.weights()):
            d = sin(pi*i/(2*N))**2
            for j, weight, mask in ((N+i, 1-d, 1-d), (2*N+i, v, d)):
                row = list(expected[j])
                for k, x in enumerate(vector):
                    term = x * weight * (mask if k == 3 else 1.)
                    row[k] += signal[j] * (term + grid[k]*(1-weight))
                expected[j] = row
        with library.mpegh_reader(hoa=True) as reader:
            hidden, x, y = reader.decode(data[i:i+1] for i in range(len(data)))
            self.assertEqual((hidden.frames, x.trim_end, y.start_sample), (0, 29, N-29))
            self.check(x, 2, expected[N:2*N-29])
            self.check(y, 2, expected[2*N:])

    def test_profile_limits(self):
        for field, options in ((Field(1, 2, 4), {}),
                               (Field(2, 1, 3), {}), (Field(2, 1, 4), {}), (Field(2, 1, 10), {}),
                               (Field(2, 1, 5), dict(phase=True)), (Field(3, 0, 5), dict(diff=3)),
                               (Field(3, 0, 2), dict(level=11)), (Field(2, 0, 6), dict(level=11)),
                               (Field(3, 2, 10), dict(level=12)), (Field(3, 0, 17), dict(level=14))):
            with self.subTest(field=field, options=options), self.assertRaises(ooa.Error) as failed:
                raw(field.config(**options))
            self.assertEqual(failed.exception.status_name, 'unsupported')
        for level in (11, 12):
            with self.assertRaises(ooa.Error) as failed:
                raw(Field(2, 0, 3).config(level=level, prediction=level-9))
            self.assertEqual(failed.exception.status_name, 'corrupt')

    def test_late_metadata_errors(self):
        field = Field(2, 0, 5)
        ids = (1, 900, 0, 33)
        first = field.au(0, ids)
        delta = field.payload(1, ids)
        # The final PsPredictionActive bit starts a byte for this payload.
        # Distinguish a missing flag, nonzero padding, and extra whole bytes.
        corrupt = [delta[:2], delta[:-1], delta[:-1] + b'\1', delta + b'\0',
                   field.payload(1, (1, 900, 0, 901)), field.payload(1, (1023, 1, 1, 1))]
        # Starting at exponent -4 with a +1 change would leave the legal
        # range. The four-bit exponent follows the absolute/type/ID fields.
        absolute = bits(field.payload(0, ids))
        underflow = align(absolute[:13] + '0000' + absolute[17:])
        # Nine active-prediction mask bits cannot fit in the seven remaining bits.
        corrupt.extend([field.payload(1, ids, predict=True), field.payload(1, (0,)*4, predict=True)])
        corrupt.append(bytes([delta[0] | 2 << 5]) + delta[1:])  # No additional coefficients.
        for status, payloads in (('corrupt', corrupt), ('unsupported', [underflow])):
            for payload in payloads:
                with self.subTest(payload=payload.hex()), raw(field.config()) as reader:
                    with self.assertRaises(ooa.Error) as failed:
                        list(reader.decode([first, field.au(1, ids, payload=payload)]))
                    self.assertEqual(failed.exception.status_name, status)
                    d = failed.exception.diagnostic
                    self.assertEqual((d['access_unit'], d['byte'], d['sample']), (1, len(first), N))
        with raw(field.config()) as reader, self.assertRaises(ooa.Error) as failed:
            reader.push(field.au(0, ids, payload=field.payload(0, ids, absolute=False)))
        self.assertEqual(failed.exception.status_name, 'corrupt')


class DirectionFiles(ObjectFile):
    def test_prediction_exit_across_repeated_edits(self):
        field, units, expected = multiple(nodes)
        cfg = field.config(preroll=True)
        prior = field.frame(**units[0], prefix='0')
        data = [field.frame(**dict(units[1], independent=True), prefix=roll(prior)),
                field.frame(**units[2], prefix='0')]
        boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
        check_repeated_edits(self, b'mha1', data, boxes, expected)

        data = [packet(2, field.frame(**u)) for u in units[:3]]
        data[0] = SYNC + packet(1, field.config()) + data[0]
        check_repeated_edits(self, b'mhm1', data, b'', expected)

    def test_reassigned_mhas(self):
        config, frames, expected = reassigned()
        report, pcm = self.decode(mhas(config, *frames), profile=PROFILE)
        self.assertEqual((report['channels'], report['frames'], report['dependent_access_units']), (9, 6*N, 5))
        compare('HOA', pcm, expected, speakers=range(9))

    def test_movie_with_embedded_direction_history(self):
        config, frames, expected = preroll()
        mhac = box(b'mhaC', bytes([1, config[0], 2, 0, len(config)]) + config)
        data, _ = wrap(*frames, codec=b'mha1', boxes=mhac, sync=[True, False],
                       edits=[(177, N+23), (116, N-41), (177, N+23)])
        cut = expected[N+23:N+200]
        edited = cut + expected[N-41:N+75] + cut
        report, pcm = self.decode(data, *MOVIE, profile=PROFILE)
        self.assertEqual((report['hoa_order'], report['hoa_normalization'], report['channels']), (3, 'n3d', 16))
        self.assertEqual((report['embedded_preroll_units'], report['decoded_access_units'], report['frames']),
                         (1, 2, len(edited)))
        compare('HOA', pcm, edited, speakers=range(16))

    def test_mhas_export_and_late_error(self):
        field = Field(2, 0, 2)
        a, b = (0, (1,)), (1, (900,))
        config = field.config(level=11)
        first = field.au(*a)
        data = mhas(config, first, field.au(*b))
        report, pcm = self.decode(data, profile=PROFILE)
        self.assertEqual((report['channels'], report['frames'], report['dependent_access_units']), (9, 2*N, 1))
        compare('HOA', pcm, field.reference(nodes, (a, b)), speakers=range(9))
        self.decode(mhas(config, first, field.au(1, (901,))), profile=PROFILE, reject=True)


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    nodes = read_nodes(sys.argv[3])
    suites = ['Directions']
    if len(sys.argv) == 5:
        ObjectFile.tool = sys.argv[4]
        suites.append('DirectionFiles')
    unittest.main(argv=sys.argv[:1], defaultTest=suites)
