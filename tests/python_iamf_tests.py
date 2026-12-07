# SPDX-License-Identifier: Apache-2.0
"""The installed Python IAMF/OAR wrapper against the installed C11 IAMF player.

--library and --python-dir name the installed SDK, --c-player the
ooa_c_iamf_player built against it, and --full and --seek the streams
ooa_iamf_c_api_fixture writes. Python's rendered PCM, valid samples and
drained tail must equal the C consumer's, byte for byte.
"""
import argparse
import array
import gc
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

block = 480


def interleave(planes):
    out = array.array("f", bytes(4 * len(planes) * (len(planes[0]) if planes else 0)))
    for c, plane in enumerate(planes):
        out[c::len(planes)] = plane
    return out


class IamfTests(unittest.TestCase):
    def setUp(self):
        self.library = ooa.Library(library_path)
        if not self.library.capabilities()["iamf_decode"]:
            self.skipTest("this SDK has no IAMF reader")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)

    def decode(self, data, **options):
        with self.library.iamf_reader(**options) as reader:
            return list(reader.decode(data[i:i + 4096] for i in range(0, len(data), 4096)))

    def test_catalogue_lists_presentations_before_decoding(self):
        data = full.read_bytes()
        catalogue = ooa.iamf.catalogue(self.library, data)
        self.assertEqual([(p.id, p.labels, p.supported) for p in catalogue.presentations],
                         [(0, (("en-us", "Moving object"),), True), (200, (("en-us", "Stereo bed"),), True)])
        self.assertEqual([(c.codec, c.decoded, c.sample_rate) for c in catalogue.codecs], [("ipcm", True, 48000)])
        self.assertEqual([(e.id, e.type, e.channels) for e in catalogue.elements], [(0, "object", 1), (20, "channel", 2)])
        mix, = catalogue.presentations[0].sub_mixes
        self.assertEqual(([e.element_id for e in mix.elements], mix.output_mix_gain_parameter_id), ([0], 31))
        self.assertEqual(data[catalogue.descriptor_bytes] >> 3, 4)  # A temporal delimiter follows.
        self.assertIsNone(ooa.iamf.catalogue(self.library, data[:9], at_end=False))
        with self.assertRaises(ooa.Error) as raised:
            ooa.iamf.catalogue(self.library, data[:9])
        self.assertEqual((raised.exception.status_name, raised.exception.diagnostic["stage"]), ("corrupt", "iamf_obu"))

    def test_frames_carry_trims_signals_and_parameters(self):
        frames = self.decode(full.read_bytes())
        infos = [f.info() for f in frames]
        self.assertEqual([i.start_sample for i in infos], [0, block, 2 * block, 3 * block])
        self.assertEqual(frames[0].copy().codec_valid[0], 17)
        self.assertEqual(frames[-1].copy().codec_valid[1], block - 23)
        native = frames[1].native()
        self.assertEqual((native.presentation_id, [e.element_id for e in native.elements]), (0, [0]))
        gain, = native.element_gains
        self.assertEqual((gain.id, gain.type, gain.subblocks[0].animation), (30, "mix_gain", "linear"))
        self.assertEqual((gain.subblocks[0].values[0][0].start, gain.subblocks[0].values[0][0].end), (0, -6))
        position, = native.positions
        self.assertEqual((position.id, position.type), (0, "polar"))
        self.assertEqual([g.id for g in native.output_gains], [31])
        scene = frames[1].scene()
        self.assertEqual((scene.start_sample, scene.sample_count, len(scene.planes)), (block, block, 1))
        bed = self.decode(full.read_bytes(), presentation=200)
        self.assertEqual([e.element_id for e in bed[0].native().elements], [20])
        self.assertNotEqual(bed[0].copy().signal_ids, frames[0].copy().signal_ids)

    def test_rendering_matches_the_c_consumer(self):
        for presentation, target in ((0, "5.1"), (0, "binaural"), (200, "5.1")):
            with self.subTest(presentation=presentation, target=target):
                frames = self.decode(full.read_bytes(), presentation=presentation)
                pcm = array.array("f")
                raw = valid = drained = 0
                with ooa.iamf.OarRenderer(self.library, frames[0], target) as renderer:
                    for frame in frames:
                        rendered = renderer.process(frame)
                        raw += rendered.sample_count
                        valid += len(rendered.valid()[0])
                        pcm.extend(interleave(rendered.planes))
                    while True:
                        tail = renderer.drain()
                        if tail is None:
                            break
                        drained += tail.sample_count
                        pcm.extend(interleave(tail.planes))
                    channels = len(renderer.channels)
                    delay = renderer.delay_samples
                out = self.work / f"c-{presentation}-{target}.f32"
                call = subprocess.run([c_player, full, target, str(presentation), out], capture_output=True, text=True,
                                      check=True)
                summary = dict(item.split("=") for item in call.stdout.splitlines()[-1].split())
                self.assertEqual((int(summary["raw_frames"]), int(summary["valid_frames"]),
                                  int(summary["drained_frames"]), int(summary["delay"])), (raw, valid, drained, delay))
                self.assertEqual(valid, 4 * block - 17 - 23)
                self.assertEqual(len(pcm), (raw + drained) * channels)
                self.assertEqual(pcm.tobytes(), out.read_bytes())
                if target == "binaural":
                    self.assertGreater(drained, 0)

    def test_refused_block_and_renderer_recovery(self):
        frames = self.decode(seek.read_bytes(), start_sample=-block - 12, epoch=4)
        self.assertEqual([f.info().start_sample for f in frames], [-block - 12, -12])
        gain = frames[0].native().element_gains[0].subblocks[0]
        self.assertEqual((gain.animation, gain.values[0][0].start, gain.end_sample - gain.begin_sample),
                         ("step", -6, block // 2))
        self.assertEqual(gain.values[0][0].control_sample, gain.begin_sample)
        with ooa.iamf.OarRenderer(self.library, frames[1], "5.1") as renderer:
            with self.assertRaises(ooa.Error) as raised:
                renderer.process(frames[0])
            self.assertEqual((raised.exception.status_name, raised.exception.diagnostic["stage"]),
                             ("unsupported", "oar_render"))
            first = renderer.process(frames[1])
            renderer.reset(4)
            self.assertEqual(renderer.process(frames[1]).planes, first.planes)

    def test_presentation_errors_and_frame_lifetime(self):
        with self.assertRaises(ooa.Error) as raised:
            self.decode(full.read_bytes(), presentation=999)
        self.assertEqual((raised.exception.status_name, raised.exception.diagnostic["stage"]), ("not_found", "iamf_obu"))
        reader = self.library.iamf_reader()
        data = full.read_bytes()
        frames = list(reader.decode([data]))
        reader.close()
        with self.assertRaises(ooa.ClosedError):
            reader.push(b"")
        copy = frames[2].copy()
        del reader
        gc.collect()
        self.assertEqual(frames[2].copy().planes, copy.planes)  # Frames hold their own references.
        frames[2].release()
        frames[2].release()
        with self.assertRaises(ooa.ClosedError):
            frames[2].copy()
        self.assertEqual(copy.sample_count, block)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--python-dir", type=Path, required=True)
    parser.add_argument("--c-player", type=Path, required=True)
    parser.add_argument("--full", type=Path, required=True)
    parser.add_argument("--seek", type=Path, required=True)
    args, rest = parser.parse_known_args()
    # A sanitizer-instrumented libooa needs its runtime loaded first, as the wrapper tests do it.
    from python_wrapper_tests import preload_sanitizer  # noqa: E402
    preload_sanitizer(str(args.library))
    library_path, c_player, full, seek = args.library, args.c_player, args.full, args.seek
    sys.path.insert(0, str(args.python_dir))
    import ooa  # noqa: E402  (the installed copy)
    import ooa.iamf  # noqa: E402
    unittest.main(argv=[sys.argv[0], *rest])
