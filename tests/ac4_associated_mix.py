# SPDX-License-Identifier: Apache-2.0
"""Part 2 main and associated channel groups mixed by ooa streams decode ac4-mix.

ETSI TS 103 190-2 §§4.8.3.17, 4.8.4 and 5.10.2.3. Each group's reference is
the same coded element decoded alone as a single-group presentation.
"""
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from fixtures.ac4_associated import frame, mono_audio, presentation_data, _audio
from fixtures.ac4_grouped_channels import frame as single

SPEAKERS = {0: ('C',), 1: ('L', 'R'), 3: ('L', 'R', 'C', 'Ls', 'Rs'), 4: ('L', 'R', 'C', 'Ls', 'Rs', 'LFE')}
# Clockwise pan angles of the 5.X horizontal plane, with L/R as in the stereo mapping.
ANGLES = {'C': 0, 'R': 30, 'Rs': 110, 'Ls': 250, 'L': 330}
TOLERANCE = 1e-8  # The references peak near 5e-3.


def db(value):
    return 0.0 if value == -math.inf else 10 ** (value / 20)


def pan(speakers, degrees):
    gains = [0.0] * len(speakers)
    if speakers == ('C',):
        return [1.0]
    alpha = degrees
    if speakers == ('L', 'R'):
        if 30 < alpha <= 150:
            alpha = 30
        elif 150 < alpha <= 180:
            alpha = 180 - alpha
        elif 180 < alpha < 210:
            alpha = 540 - alpha
        elif 210 <= alpha < 330:
            alpha = 330
    plane = sorted((ANGLES[s], i) for i, s in enumerate(speakers) if s in ANGLES)
    for j, (a, i) in enumerate(plane):
        b, k = plane[(j + 1) % len(plane)]
        b += 360 if b <= a else 0
        x = alpha if alpha >= a else alpha + 360
        if a <= x < b:
            r = (x - a) / (b - a)
            gains[i] += math.cos(r * math.pi / 2)
            gains[k] += math.sin(r * math.pi / 2)
            return gains
    raise AssertionError(degrees)


class Metadata:
    """Presentation substream fields of one frame and their decoded values."""

    def __init__(self, gains=None, keep=False, associated=None):
        self.gains, self.keep, self.associated = gains, keep, associated

    def data(self, mode):
        return presentation_data(mode, gains=self.gains, keep=self.keep, associated=self.associated)


def scale(code):
    return 0.0 if code is None else -math.inf if code == 255 else -0.3 * code


def model(metas, main_mode, associated_mode, modes, user_db=0.0, positions=(0, 1)):
    """Per-frame (main gains, associated matrix) after b_keep, as in §§4.8.3.17 and 4.8.4."""
    out, sg = [], [0.0, 0.0]
    speakers = SPEAKERS[main_mode]
    for meta, mode in zip(metas, modes):
        if meta.gains is not None and not meta.keep:
            sg = [-math.inf if g == 63 else -0.25 * g for g in meta.gains]
        elif meta.gains is None and not meta.keep:
            sg = [0.0, 0.0]
        main_sg, associated_sg = db(sg[positions[0]]), db(sg[positions[1]])
        a = meta.associated
        main = [0.0] * len(speakers)
        if mode != 'associated':
            for ch, s in enumerate(speakers):
                level = 0.0
                if mode == 'combined' and a is not None:
                    level = scale(a.get('main')) + (scale(a.get('centre')) if s == 'C' else 0) + \
                        (scale(a.get('front')) if s in ('L', 'R') else 0)
                main[ch] = main_sg * db(level)
        factor = 0.0 if mode == 'main' else associated_sg * db(user_db)
        if associated_mode == 0:
            degrees = 1.5 * a['pan'] if a is not None and a.get('pan') is not None else 0.0
            matrix = [[g * factor] for g in pan(speakers, degrees)]
        else:
            inputs = SPEAKERS[associated_mode]
            matrix = [[factor if s == t else 0.0 for t in inputs] for s in speakers]
        out.append((main, matrix))
    return out


def combine(main_blocks, associated_blocks, gains):
    out = []
    for m, a, (g, matrix) in zip(main_blocks, associated_blocks, gains):
        channels, inputs = len(g), len(matrix[0])
        for i in range(len(m) // channels):
            for ch in range(channels):
                out.append(g[ch] * m[i*channels + ch] +
                           sum(matrix[ch][k] * a[i*inputs + k] for k in range(inputs)))
    return out


class AssociatedMix(unittest.TestCase):
    def run_tool(self, data, *args, reject=None):
        with tempfile.TemporaryDirectory() as directory:
            source, output = Path(directory) / 'input', Path(directory) / 'audio.f32le'
            source.write_bytes(data)
            result = subprocess.run([self.tool, 'decode', 'ac4-mix', source, output, *map(str, args)],
                                    capture_output=True)
            if reject is not None:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(reject, result.stderr.decode())
                self.assertFalse(output.exists())
                return None
            self.assertEqual(result.returncode, 0, result.stderr)
            pcm = output.read_bytes()
            return json.loads(result.stdout), list(struct.unpack(f'<{len(pcm)//4}f', pcm))

    def references(self, count, main_mode, associated_mode, *, index=13, independent=None):
        """Per-block PCM of each group decoded alone, with the same elements."""
        independent = independent or (lambda i: i % 2 == 0)
        result = []
        for mode, audio in ((main_mode, _audio(main_mode, index)),
                            (associated_mode, mono_audio(index) if associated_mode == 0
                             else _audio(associated_mode, index))):
            units = [single(mode, i, index=index, independent=independent(i), audio=audio) for i in range(count)]
            with library.ac4_reader(grouped_channels=True, multichannel=3 <= mode <= 4) as reader:
                result.append([list(block.pcm) for block in reader.decode(units)])
        return result

    def assertClose(self, actual, expected):
        self.assertEqual(len(actual), len(expected))
        worst = max((abs(x - y) for x, y in zip(actual, expected)), default=0.0)
        self.assertLess(worst, TOLERANCE)

    def test_stereo_main_with_mono_commentary(self):
        units = [frame(i, independent=i % 2 == 0) for i in range(4)]
        main, associated = self.references(4, 1, 0)
        flat = [x for block in main for x in block]
        summary, pcm = self.run_tool(b''.join(units), '--mix', 'main')
        self.assertEqual(pcm, flat)  # Main only passes the main group unchanged.
        self.assertEqual((summary['profile'], summary['speakers'], summary['main_group'], summary['associated_group'],
                          summary['associated_channels'], summary['associated_classifier'], summary['mix'],
                          summary['frames'], summary['access_units']),
                         ('ac4_main_associated_asf', ['L', 'R'], 0, 1, 1, None, 'main', 8192, 4))
        metas = [Metadata()] * 4
        for mode, gain in (('associated', 0.0), ('combined', 0.0), ('combined', -6.0), ('associated', -40.0)):
            with self.subTest(mode=mode, gain=gain):
                summary, pcm = self.run_tool(b''.join(units), '--mix', mode, '--associated-gain', gain)
                self.assertEqual((summary['mix'], summary['associated_gain_db']), (mode, gain))
                self.assertClose(pcm, combine(main, associated, model(metas, 1, 0, [mode] * 4, gain)))
        # Without pan_associated the commentary sits at 0 degrees, between L and R.
        self.assertAlmostEqual(pan(('L', 'R'), 0)[0], math.sqrt(0.5))

    def test_presentation_gains_follow_each_frame(self):
        metas = [Metadata([4, 12], associated=dict(main=10, centre=20, front=5, pan=20)),
                 Metadata(keep=True, associated=dict(pan=100)),
                 Metadata(),
                 Metadata([0, 63], associated=dict(main=255)),
                 Metadata(keep=True, associated=dict(pan=160)),
                 Metadata([2, 0], associated=dict(front=255, pan=0xef))]
        units = [frame(i, 4, independent=i % 2 == 0, presentation=m.data(4)) for i, m in enumerate(metas)]
        main, associated = self.references(len(units), 4, 0)
        for mode in ('main', 'associated', 'combined'):
            with self.subTest(mode=mode):
                summary, pcm = self.run_tool(b''.join(units), '--mix', mode, '--associated-gain', -3)
                self.assertEqual((summary['speakers'], summary['associated_metadata_frames']),
                                 (list(SPEAKERS[4]), 5))
                self.assertClose(pcm, combine(main, associated, model(metas, 4, 0, [mode] * 6, -3.0)))

    def test_stereo_commentary_in_surround_main(self):
        metas = [Metadata([8, 4], associated=dict(main=3, centre=6, front=9)), Metadata(keep=True)]
        units = [frame(i, 4, 1, independent=i == 0, presentation=m.data(4)) for i, m in enumerate(metas)]
        main, associated = self.references(2, 4, 1, independent=lambda i: i == 0)
        summary, pcm = self.run_tool(b''.join(units))
        self.assertEqual(summary['associated_channels'], 2)
        self.assertClose(pcm, combine(main, associated, model(metas, 4, 1, ['combined'] * 2)))

    def test_roles_from_content_classifiers(self):
        # Table 54. The presentation lists the commentary first, and its
        # payload takes the lower substream index. sg_gain follows the list.
        metas = [Metadata([12, 4], associated=dict(pan=10)), Metadata([20, 0])]
        units = [frame(i, 1, 0, independent=True, config=5, refs=(1, 0), classifiers=(0, 5), swap_slots=True,
                       presentation=m.data(1)) for i, m in enumerate(metas)]
        main, associated = self.references(2, 1, 0, independent=lambda i: True)
        summary, pcm = self.run_tool(b''.join(units))
        self.assertEqual((summary['main_group'], summary['associated_group'], summary['associated_classifier']),
                         (1, 0, 5))
        self.assertClose(pcm, combine(main, associated, model(metas, 1, 0, ['combined'] * 2, positions=(1, 0))))
        for classifiers in ((2, 5), (0, 1), (0, 4)):
            data = frame(0, config=5, classifiers=classifiers)
            self.run_tool(data, reject='unsupported AC-4 substream group roles')
        self.run_tool(frame(0, config=5, classifiers=(0, None)), reject='without content classifier')

    def test_switching_keeps_both_histories(self):
        count = 6
        units = [frame(i, independent=i % 3 == 0) for i in range(count)]
        main, associated = self.references(count, 1, 0, independent=lambda i: i % 3 == 0)
        modes = ['main', 'associated', 'associated', 'combined', 'main', 'combined']
        summary, pcm = self.run_tool(b''.join(units), '--mix', 'main',
                                     '--mix-switch', '1:associated,3:combined,4:main,5:combined')
        self.assertEqual((summary['mix_switches'], summary['access_units']), (4, count))
        self.assertClose(pcm, combine(main, associated, model([Metadata()] * count, 1, 0, modes)))
        # A preroll keeps the clock and mixes the remaining blocks the same way.
        _, later = self.run_tool(b''.join(units), '--mix', 'main', '--preroll', 2,
                                 '--mix-switch', '1:associated,3:combined,4:main,5:combined')
        self.assertEqual(later, pcm[2*2048*2:])

    def test_last_frame_drains_with_its_own_mode(self):
        # 30000/1001 fps resamples each group. The final block leaves on finish.
        index, count = 3, 6
        units = [frame(i, index=index, independent=i % 2 == 0) for i in range(count)]
        main, associated = self.references(count, 1, 0, index=index)
        self.assertEqual(len(main), count)
        modes = ['combined'] * (count - 1) + ['associated']
        summary, pcm = self.run_tool(b''.join(units), '--mix-switch', f'{count-1}:associated')
        self.assertEqual((summary['stage'], summary['frames']), ('resampled_imdct', sum(len(b) for b in main) // 2))
        self.assertClose(pcm, combine(main, associated, model([Metadata()] * count, 1, 0, modes)))
        tail = len(main[-1])
        self.assertGreater(tail, 0)
        self.assertClose(pcm[-tail:], [g * x for x in associated[-1] for g in pan(('L', 'R'), 0)])

    def test_rejected_layouts(self):
        cases = (
            (frame(0, 1, 4), 'unsupported AC-4 associated channels outside the main layout'),
            (frame(0, 1, 1, multipliers=(True, False)), 'sampling frequency difference between main and associated'),
            (frame(0, config=0), 'unsupported AC-4 presentation configuration for main and associated mixing'),
            (frame(0, presentation=presentation_data(1, associated=dict(pan=0xf0))), 'invalid AC-4 pan_associated'),
            (frame(0, 1, 1, presentation=presentation_data(1, associated=dict(pan=4))),
             'conflicting AC-4 associated mono flag'),
            (single(1, 0), 'requires main and associated substream groups'),
        )
        for data, message in cases:
            with self.subTest(message=message):
                self.run_tool(data, reject=message)
        # The single-group decoders keep refusing a presentation with two groups.
        with library.ac4_reader(grouped_channels=True) as reader:
            with self.assertRaises(Exception):
                list(reader.decode([frame(0)]))


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    AssociatedMix.tool = sys.argv[3]
    unittest.main(argv=sys.argv[:1])
