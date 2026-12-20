# SPDX-License-Identifier: Apache-2.0
"""Cartesian ADM Objects from BW64 to loudspeaker PCM against Python EAR gains."""
import argparse
from contextlib import nullcontext
import sys
import unittest

from fixtures import adm_allocentric as scene


def expected(gains, channel, index):
    block, offset = divmod(index, scene.LENGTH)
    gain = gains[block][channel]
    if block == len(scene.BLOCKS) - 1 and offset < 12:
        # The 0.25 ms ramp interpolates endpoint gains on the programme clock.
        previous = gains[block - 1][channel]
        gain = previous + (gain - previous) * offset / 12
    return scene.SAMPLES[index] * gain


class AllocentricTests(unittest.TestCase):
    def test_cartesian_objects(self):
        source = scene.wave()
        for layout, gains in scene.GAINS.items():
            for native in (True, False):
                with self.subTest(layout=layout, native=native), library.adm_reader(source) as reader, \
                        library.renderer(layout, sample_rate=48000, adm_cartesian="allocentric") as renderer:
                    start = 0
                    read = reader.read_native if native else reader.read
                    while (frame := read(4096 if native else 5)) is not None:
                        with frame if native else nullcontext():
                            output = renderer.process(frame)
                        self.assertEqual((output.start_sample, output.delay_samples, len(output.planes)),
                                         (start, 0, len(gains[0])))
                        for channel, plane in enumerate(output.planes):
                            self.assertEqual(len(plane), reader.position - start)
                            for i, actual in enumerate(plane, start):
                                self.assertAlmostEqual(actual, expected(gains, channel, i), delta=1e-6,
                                                       msg=f"sample {i}, output {channel}")
                        start = reader.position
                    self.assertEqual(start, len(scene.SAMPLES))
                    self.assertIsNone(renderer.drain())

    def test_gain_and_diffuse(self):
        # EAR Renderer with the same axis order as the gain vectors. Shift
        # the object by 255 samples in EAR and keep the full 512-tap response.
        energy = (.7194345502, .7892974351, 3.668340499, 0, 3.6518073673, 2.0347066973,
                  .4391272278, .2406328632, 5.9735586786, 5.4767740121, 4.4021995181, 2.3585898173)
        planes = [[] for _ in energy]
        with library.adm_reader(scene.wave(diffuse=True)) as reader, library.renderer(
                "7.1.4", sample_rate=48000, adm_cartesian="allocentric", decorrelate=True) as renderer:
            while (frame := reader.read_native(7)) is not None:
                with frame:
                    output = renderer.process(frame)
                self.assertEqual(output.delay_samples, 255)
                for plane, values in zip(planes, output.planes):
                    plane.extend(values)
            tail = renderer.drain()
            self.assertEqual((tail.start_sample, tail.sample_count, tail.filter_tail), (len(scene.SAMPLES), 511, True))
            for plane, values, reference in zip(planes, tail.planes, energy):
                plane.extend(values)
                self.assertAlmostEqual(sum(x * x for x in plane), reference, delta=1e-5)
            self.assertIsNone(renderer.drain())
        for sample, channel, value in ((135, 8, -.2164499318), (372, 9, -.3405073281), (670, 10, .1031070759)):
            self.assertAlmostEqual(planes[channel][sample], value, delta=1e-6)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--library", required=True)
    parser.add_argument("--python-dir", required=True)
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa

    library = ooa.Library(args.library)
    unittest.main(argv=[sys.argv[0]])
