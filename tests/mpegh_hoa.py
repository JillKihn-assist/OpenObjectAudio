# SPDX-License-Identifier: Apache-2.0
"""First-order MPEG-H ambient HOA from FD spectra to ACN/N3D and speaker PCM."""
import math
import sys
import unittest

from adm_hoa import DECODE
from coded_mp4_fixture import box, movie
from fixtures import mpegh_bed as bed, mpegh_hoa as hoa, mpegh_oam as oam
from fixtures.mpegh_fd import N, align, bits
from mpegh_bed import mhas
from mpegh_fd_cli import MOVIE, TRACK
from mpegh_lengths import element
from mpegh_mp4 import SYNC, TRIM, packet
from mpegh_oam import ObjectFile


PROFILE = 'mpegh-hoa'
FIRST = hoa.metadata(hoa.START, *hoa.FIRST)
DELTA = hoa.metadata(None, *hoa.SECOND)


def raw(config):
    return library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=config)


def trimmed(head, tail):
    first, second = hoa.frames()
    return (SYNC + packet(1, hoa.config()) + packet(17, (0xa000 + head).to_bytes(2, 'big'))
            + packet(2, first) + packet(17, (0x8000 + tail).to_bytes(2, 'big')) + packet(2, second))


class HoaHost(unittest.TestCase):
    def check_block(self, block, expected):
        self.assertEqual((block.hoa_order, block.hoa_normalization), (1, 'n3d'))
        self.assertEqual((block.bed_channels, block.speakers, block.cicp_layout, block.cicp_speakers), (0, (), 0, ()))
        self.assertEqual((block.object_count, block.object_updates, block.uniform_spread), (0, (), None))
        self.assertEqual((block.sample_rate, block.channels, block.frames), (48000, 4, len(expected)))
        self.assertEqual(len(block.pcm), 4 * block.frames)
        for n, row in enumerate(expected):
            for acn, value in enumerate(row):
                self.assertAlmostEqual(block.pcm[4*n + acn], value, delta=1e-7,
                                       msg=f'AU {block.access_unit}, ACN {acn}, sample {n}')

    def test_opt_in(self):
        self.assertTrue(library.capabilities()['mpegh_fd_hoa'])
        with self.assertRaises(TypeError):
            library.mpegh_reader(hoa=1)
        for options in (dict(bed=True), dict(objects=True), dict(spread=True), dict(objects=True, spread=True)):
            with self.assertRaises(ValueError):
                library.mpegh_reader(hoa=True, **options)
        for options in ({}, dict(bed=True), dict(objects=True), dict(objects=True, spread=True)):
            with self.assertRaises(ooa.Error) as error:
                library.mpegh_reader(input_mode='access_unit', raw_config=hoa.config(), **options)
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_transport_packing_and_gain_history(self):
        expected = hoa.reference()
        for sequence in ('PSS', 'SSSS', 'PP'):
            config = hoa.config(sequence=sequence, default=len(FIRST))
            frames = hoa.frames(sequence=sequence, use_default=True)
            with self.subTest(sequence=sequence), raw(config) as reader:
                blocks = list(reader.decode(frames))
                self.assertEqual(len(blocks), 2)
                for i, block in enumerate(blocks):
                    self.assertEqual((block.access_unit, block.start_sample, block.independent), (i, i*N, not i))
                    self.check_block(block, expected[i*N:(i+1)*N])
                reader.reset()
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(frames[1])
                self.assertEqual(failed.exception.status_name, 'unsupported')
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode(frames, preroll=1)), blocks[1:])

        # A larger maximum adds one bit to each absolute exponent. The second
        # AU replaces the previous endpoints even though its spectra are dependent.
        first = hoa.metadata(hoa.START, *hoa.FIRST, maximum=7)
        second = hoa.metadata((0, 3, 0, 2), *hoa.SECOND, maximum=7)
        with raw(hoa.config(hoa=hoa.descriptor(maximum=7))) as reader:
            a, b = reader.decode((hoa.au(0, first), hoa.au(1, second)))
            self.check_block(a, expected[:N])
            self.check_block(b, [tuple(x * .5 for x in row) for row in expected[N:]])

    def test_channel_lengths_after_hoa(self):
        # The extension is measured in bytes. The pair and two single
        # elements that follow have individual bit limits.
        config = bits(hoa.config())
        flag = 26 + 5 + 8 + 4
        cfg = align(config[:flag] + '1' + config[flag+1:])
        frames = []
        for i, md in enumerate((FIRST, DELTA)):
            core = ''.join(element(bed.audio_bits(4, i, sequence=kind, frequencies=f))
                           for kind, f in zip('PSS', ((4, 5), (6,), (7,))))
            frames.append(align(str(1-i) + '10' + f'{len(md):08b}' + bits(md) + core))
        with raw(cfg) as reader:
            a, b = reader.decode(frames)
        expected = hoa.reference()
        self.check_block(a, expected[:N])
        self.check_block(b, expected[N:])

    def test_pre_roll_and_truncation(self):
        with raw(hoa.config(preroll=True)) as reader:
            a, b = reader.decode(hoa.frames(preroll=True))
        self.assertEqual((a.preroll_count, b.preroll_count), (1, 0))
        primed = hoa.reference(preroll=True)
        self.check_block(a, primed[:N])
        self.check_block(b, primed[N:])

        # A hidden first AU still advances the FD overlap and all four exponents.
        expected = hoa.reference()
        for head in (319, N):
            data = trimmed(head, 79)
            with library.mpegh_reader(hoa=True) as reader:
                a, b = reader.decode(data[i:i+1] for i in range(len(data)))
            self.assertEqual((a.trim_start, b.trim_end, b.start_sample), (head, 79, N-head))
            self.check_block(a, expected[head:N])
            self.check_block(b, expected[N:-79])
            if head == N:
                self.assertIsNone(a.scene())

    def test_profile_limits(self):
        for cfg in (bed.config(4), oam.config(True), hoa.config(last=True), hoa.config(fragmented=True),
                    hoa.config(sequence='PSF'), hoa.config(sequence='PS'), hoa.config(sequence='PSSS')):
            with self.subTest(config=cfg.hex()), self.assertRaises(ooa.Error):
                raw(cfg)
        for options in (dict(order=2), dict(minimum=0), dict(single=False), dict(screen=True),
                        dict(nfc=True), dict(phase=True), dict(pred=1), dict(param=1), dict(length=3)):
            with self.subTest(options=options), self.assertRaises(ooa.Error):
                raw(hoa.config(hoa=hoa.descriptor(**options)))
        for descriptor in (hoa.descriptor()[:-1], hoa.descriptor() + b'\0'):
            with self.assertRaises(ooa.Error) as error:
                raw(hoa.config(hoa=descriptor))
            self.assertEqual(error.exception.status_name, 'corrupt')

    def test_invalid_metadata(self):
        first, _ = hoa.frames()
        # Every independent AU needs absolute exponents, even during continuous playback.
        for bad in (hoa.au(0, DELTA), hoa.au(1, DELTA[:-1]), hoa.au(1, DELTA + b'\0'),
                    hoa.au(1, DELTA[:-1] + bytes([DELTA[-1] | 1]))):
            with self.subTest(au=bad.hex()), raw(hoa.config()) as reader:
                with self.assertRaises(ooa.Error) as error:
                    list(reader.decode((first, bad)))
                self.assertEqual(error.exception.status_name, 'corrupt')
                d = error.exception.diagnostic
                self.assertEqual((d['access_unit'], d['byte'], d['sample']), (1, len(first), N))

        # Both endpoint limits and an overlong unary step.
        for exponent, change in ((-3, 1), (4, -1), (4, 7)):
            payload = hoa.metadata((exponent,)*4, (change,)*4, (False,)*4)
            with raw(hoa.config()) as reader, self.assertRaises(ooa.Error) as error:
                reader.push(hoa.au(0, payload))
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_speaker_render(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        with library.mpegh_reader(hoa=True, epoch=7) as reader:
            frames = [b.scene() for b in reader.decode([trimmed(319, 79)])]
        expected = hoa.reference()[319:-79]
        for frame in frames:
            field, = frame.elements
            self.assertEqual((frame.epoch, field.kind, field.hoa_normalization), (7, 'hoa', 'n3d'))
            self.assertEqual(field.signal_ids, frame.signal_ids)
            self.assertEqual([c.acn for c in field.hoa_components], [0, 1, 2, 3])
        for layout, count in (('2.0', 2), ('5.1', 6), ('7.1', 8), ('5.1.4', 10), ('7.1.4', 12)):
            with self.subTest(layout=layout), library.renderer(layout, sample_rate=48000, epoch=7) as renderer:
                start = 0
                for frame in frames:
                    output = renderer.process(frame)
                    self.assertEqual((output.start_sample, output.sample_count, len(output.planes), output.delay_samples),
                                     (start, frame.sample_count, count, 0))
                    for ch, plane in enumerate(output.planes):
                        if ch == 3:
                            self.assertFalse(any(plane))
                        else:
                            self.assertGreater(max(map(abs, plane)), 1e-4)
                        if count == 10:
                            # The independent 5.1.4 AllRAD matrix takes SN3D coefficients.
                            w, y, z, x = DECODE[ch]
                            for i, sample in enumerate(plane, start):
                                a, b, c, d = expected[i]
                                value = w*a + (y*b + z*c + x*d) / math.sqrt(3)
                                self.assertAlmostEqual(sample, value, delta=1e-6)
                    start += output.sample_count
                self.assertEqual(start, len(expected))
                self.assertIsNone(renderer.drain())


class HoaCli(ObjectFile):
    def check(self, data, expected, *options, embedded=0):
        report, pcm = self.decode(data, *options, profile=PROFILE)
        fields = dict(profile='mpegh_hoa_fd', hoa_order=1, hoa_normalization='n3d', speakers=[],
                      channels=4, sample_rate=48000, frames=len(expected), embedded_preroll_units=embedded,
                      dependent_access_units=1)
        self.assertEqual({k: report[k] for k in fields}, fields)
        bed.compare('HOA', pcm, expected, speakers='WYZX')
        return report

    def test_mhas_and_late_error(self):
        cfg = hoa.config()
        first, second = hoa.frames()
        data = mhas(cfg, first, second)
        self.check(data, hoa.reference()[N:], '--preroll', '1')
        self.decode(data, profile='mpegh-fd', reject=True)
        for payload in (None, DELTA[:-1], DELTA + b'\0'):
            self.decode(mhas(cfg, first, hoa.au(1, payload)), profile=PROFILE, reject=True)

    def test_movie_time(self):
        for codec in (b'mhm1', b'mha1'):
            bare = codec == b'mha1'
            cfg = hoa.config(preroll=bare)
            first, second = hoa.frames(preroll=bare)
            expected = hoa.reference(preroll=bare)
            if bare:
                boxes = box(b'mhaC', bytes([1, cfg[0], 6, 0, len(cfg)]) + cfg)
                ticks = [N, N]
            else:
                boxes = b''
                first = SYNC + packet(1, cfg) + TRIM + packet(2, first)
                second = packet(17, b'\x80\x4f') + packet(2, second)
                ticks = [N-96, N-79]
                expected = expected[96:-79]
            edge = ticks[0]
            # The first sample at or after +11.2 and -30.93 samples
            # from the boundary is at +12 and -30, respectively.
            repeat = expected[edge+12:edge+78]
            edited = repeat + [(0.,)*4]*7 + expected[edge-30:edge+34] + repeat
            deltas = [round(n * 15 / 8) for n in ticks]
            for origin in (None, 2**45 + 7):
                with self.subTest(codec=codec, fragmented=origin is not None):
                    t = (origin or 0) + deltas[0]
                    cuts = [(66, t+21), (7, -1), (64, t-58), (66, t+21)]
                    data, _ = movie([first, second], deltas, codec, boxes, scale=90000, movie_scale=48000,
                                    sync=[True, False], start=origin, edits=cuts, edit_version=1)
                    self.check(data, expected, *TRACK, embedded=int(bare))
                    report = self.check(data, edited, *MOVIE, embedded=int(bare))
                    self.assertEqual((report['decoded_access_units'], report['empty_edit_frames']), (2, 7))


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    suites = ['HoaHost']
    if len(sys.argv) == 4:
        ObjectFile.tool = sys.argv[3]
        suites.append('HoaCli')
    unittest.main(argv=sys.argv[:1], defaultTest=suites)
