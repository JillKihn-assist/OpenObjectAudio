# SPDX-License-Identifier: Apache-2.0
"""BS.2127-1 §8. Cartesian DirectSpeakers from BW64 to loudspeaker PCM."""
import argparse
from contextlib import nullcontext
from dataclasses import replace
import sys
import unittest

from fixtures import adm_allocentric, adm_cartesian_direct as scene


# Python EAR 5bb17b4 DirectSpeakersRenderer, in OOA output order.
# Entries give the channel index for a unit gain or a sparse panning vector.
HALF_POWER = 2 ** -.5
# M+090 label, rear corner, upper left midpoint, ordered alternative labels.
TARGETS = {
    "2.0": (1, 0, 0, 1),
    "5.1": (1, 4, {0: HALF_POWER, 4: HALF_POWER}, 1),
    "5.1.2-top-front": (1, 4, 6, 6),
    "5.1.2": (1, 4, 6, 7),
    "7.1": (4, 6, 4, 1),
    "7.1.2": (4, 6, 8, 9),
    "5.1.4": (1, 4, {6: HALF_POWER, 8: HALF_POWER}, 6),
    "7.1.4": (4, 6, {8: HALF_POWER, 10: HALF_POWER}, 1),
    "9.1.6": (4, 6, 12, 8),
}


def expected(blocks, routes, channel, i):
    k, offset = divmod(i, scene.LENGTH)
    route = routes[k]
    weight = float(channel == route) if isinstance(route, int) else route.get(channel, 0)
    gain = blocks[k].gain
    if blocks[k].jump and offset < 7:
        previous = blocks[k - 1].gain
        gain = previous + (gain - previous) * offset / 7
    return scene.sample(i) * scene.OBJECT_GAIN * gain * weight


class CartesianDirectTests(unittest.TestCase):
    def check_pcm(self, blocks, routes, layout="7.1.4", *, screen="default", start=0,
                  low=None, high=None, modes=("direct", "all")):
        self.assertEqual(len(blocks), len(routes))
        source = scene.wave(blocks, low=low, high=high)
        channels = len(adm_allocentric.GAINS[layout][0])
        for native, mode in zip((True, False), modes):
            with self.subTest(layout=layout, mode=mode), library.adm_reader(source) as reader, \
                    library.renderer(layout, sample_rate=48000, adm_cartesian=mode, screen=screen) as renderer:
                if start:
                    reader.seek(start, epoch=1)
                    renderer.reset(1)
                read = reader.read_native if native else reader.read
                position = start
                while (frame := read(4096 if native else 5)) is not None:
                    with frame if native else nullcontext():
                        output = renderer.process(frame)
                    self.assertEqual((output.start_sample, output.delay_samples, len(output.planes)),
                                     (position, 0, channels))
                    for channel, plane in enumerate(output.planes):
                        self.assertEqual(len(plane), reader.position - position)
                        for i, value in enumerate(plane, position):
                            self.assertAlmostEqual(value, expected(blocks, routes, channel, i), delta=1e-7,
                                                   msg=f"sample {i}, output {channel}")
                    position = reader.position
                self.assertEqual(position, scene.LENGTH * len(blocks))
                self.assertIsNone(renderer.drain())

    def test_routing_and_point_fallback(self):
        for layout, (side, rear, upper, label) in TARGETS.items():
            # The origin, interior and exterior points also appear in the Objects vectors.
            origin, point, outside = (dict(enumerate(row)) for row in adm_allocentric.GAINS[layout][1:4])
            lfe = {} if layout == "2.0" else 3
            routes = (1, side, rear, upper, point, 0, lfe, lfe, lfe, label, origin, outside)
            self.check_pcm(scene.ROUTES, routes, layout)

    def test_frequency(self):
        # §6.3 lowered the threshold from 200 Hz (still used by EAR 5bb17b4) to 120 Hz.
        blocks = (scene.Block((-1, 1, 0)),)
        for low, high, channel in ((120, None, 3), (121, None, 0), (120, 20, 0)):
            with self.subTest(low=low, high=high):
                self.check_pcm(blocks, (channel,), low=low, high=high)
        self.check_pcm(blocks, (3,), low=121, modes=("polar", "allocentric"))

    def test_bounds(self):
        self.check_pcm(scene.BOUNDS, (
            4, 11, 0, {0: .38268343237, 2: .92387953251},
            {0: HALF_POWER, 2: HALF_POWER}, {0: .70711122406, 2: .70710233829}, 0,
            {1: .27059805007, 2: .65328148244, 4: .39284747919, 5: .58793780121},
        ))
        with library.adm_reader(scene.wave(scene.BOUNDS)) as reader:
            reader.seek(scene.LENGTH)
            speaker = reader.read(1).elements[0].adm_direct_speaker
            self.assertEqual((speaker.x_min, speaker.x_max, speaker.y_min, speaker.y_max, speaker.z_min, speaker.z_max),
                             (None, 1, -1, None, None, 1))

    def test_screen_edge_lock(self):
        # U+045 compensation, absolute bounds after locking, label precedence.
        self.check_pcm(scene.SCREEN, ({0: .69369307028, 2: .19974347971, 8: .68523253125, 9: .09668942384}, 2, 1))
        self.check_pcm(scene.SCREEN, ({0: .72141049987, 2: .02596967702, 6: .69190856996, 7: .01244979420}, 2, 1),
                       "5.1.4")
        self.check_pcm(scene.SCREEN, ({1: .65328148244, 2: .65328148244, 8: .14644660941, 9: .35355339059}, 0, 1),
                       screen=None)
        self.check_pcm(scene.SCREEN, (
            {8: .93303617354, 9: .31515588891, 10: .16442540865, 11: .05553872111},
            {1: .76137710315, 5: .64830926787}, 1,
        ), screen=ooa.scene.CartesianScreen(1.5, .25, .875, .25, 1.5))

    def test_gain_ramp_and_seek(self):
        # BS.2076-3 §9.3. The first seven samples of the second block interpolate gain.
        first = scene.BOUNDS[0]
        blocks = (first, replace(first, gain=.25, jump=True))
        self.check_pcm(blocks, (4, 4))
        self.check_pcm(blocks, (4, 4), start=scene.LENGTH + 3)

    def test_legacy_direct_speakers(self):
        # ABI 1.56 routes the rear corner through the polar panner in both modes.
        self.check_pcm((scene.ROUTES[2],), ({4: .77733429, 6: .62908777},), modes=("polar", "allocentric"))
        for blocks in (scene.BOUNDS, scene.SCREEN):
            for mode in ("polar", "allocentric"):
                with self.subTest(mode=mode, block=blocks[0]), library.adm_reader(scene.wave(blocks)) as reader, \
                        library.renderer("7.1.4", sample_rate=48000, adm_cartesian=mode) as renderer:
                    frame = reader.read()
                    with self.assertRaises(ooa.Error) as error:
                        renderer.process(frame)
                    self.assertEqual(error.exception.status_name, "unsupported")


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
