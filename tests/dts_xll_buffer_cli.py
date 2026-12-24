# SPDX-License-Identifier: Apache-2.0
"""DTS-HD XLL smoothing across packets, movie edits and seek checkpoints."""
from itertools import accumulate
import json
from pathlib import Path
from struct import iter_unpack
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_hd_container_cli import dts_track
from dts_hd_mp4_cli import hd, movie
from dts_mp4_cli import clip, rows


OBJECTS = "--dts-native-objects"


class BufferedXll(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.work = Path(tmp.name)
        subprocess.run([fixture, cls.work], check=True)
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))
        cls.whole = cls.work / "d4-history.dts"
        cls.raw = cls.work / "d4-pbr.dts"
        # Keep part of the initial Core and cut through buffered XLL in a later AU.
        track = hd(cls.raw, edits=((192, 1448), (2073, 1895)))
        cls.sizes = list(map(len, track.samples))
        offsets = list(accumulate(cls.sizes, initial=0))[:-1]
        cls.sources = {cls.raw: (offsets, [(0, 4096)])}
        for segmented in (False, True):
            path = cls.work / ("fragmented.mp4" if segmented else "plain.mp4")
            data, positions = movie(track, movie_clock=48000, fragmented=segmented, fragment_size=2)
            path.write_bytes(data)
            cls.sources[path] = (positions[0], [(192, 1640), (2073, 3968)])
        path = cls.work / "laced.mkv"
        # The first lace contains both the Core fallback and the AU that
        # completes the first lossless frame.
        first = (track.samples[0] + track.samples[1], *track.samples[2:4])
        blocks = [(1, 0, first, 8_000_000, "ebml", 43),
                  (1, 43, track.samples[4:], -4_000_000, "xiph", 42)]
        path.write_bytes(matroska_tracks([dts_track()], blocks))
        cls.sources[path] = (offsets, [(0, 1664), (2240, 4096)])

    def invoke(self, *args):
        result = subprocess.run(args, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, (args, result.stderr))
        return result.stdout

    def inspect(self, src):
        return [r for r in rows(self.invoke(cli, "inspect", src, OBJECTS)) if r["type"] == "frame"]

    def test_core_alone_cannot_establish_an_object_presentation(self):
        src = self.work / "prefix.mkv"
        first = hd(self.raw).samples[0]
        src.write_bytes(matroska_tracks([dts_track()], [(1, 0, first, 0)]))
        track, = rows(self.invoke(cli, "tracks", src))
        self.assertFalse(track["codec_supported"])
        self.assertNotIn("dts_profile_option", track)
        report = self.work / "prefix.jsonl"
        pcm = self.work / "prefix.f32"
        cases = [(cli, "inspect", src, OBJECTS, "-o", report),
                 (streams, "decode", "dts-xll-core", src, pcm, "--coded-stream", "0")]
        if self.caps["features"]["scene_render"]:
            render = (cli, "render", src, OBJECTS, "--target", "5.1")
            cases.append((*render, "-o", self.work / "prefix.wav"))
            if self.caps["dts_native_hd_seek"]:
                schedule = self.work / "prefix.tsv"
                schedule.write_text("0 100\n", encoding="ascii")
                cases.append((*render, "--ranges", schedule, "-o", self.work / "excerpt.wav"))
        for args in cases:
            with self.subTest(command=args):
                before = set(self.work.iterdir())
                result = subprocess.run(args, capture_output=True)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertEqual(set(self.work.iterdir()), before)

    def test_unrecovered_mp4_diagnostic_uses_file_offset(self):
        packet = hd(self.raw).samples[0]
        prefix = self.work / "prefix.dts"
        prefix.write_bytes(packet)
        for fragmented in (False, True):
            src = self.work / "prefix.mp4"
            data, offsets = movie(hd(prefix), movie_clock=48000, fragmented=fragmented)
            src.write_bytes(data)
            result = subprocess.run([cli, "inspect", src, OBJECTS], capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            error, = (json.loads(s) for s in result.stderr.splitlines() if s.startswith("{"))
            self.assertEqual((error["operation"], error["au"], error["sample"], error["byte"]),
                             ("dts_finish", 1, 512, offsets[0][0] + len(packet)))

    def test_probe_uses_recovered_stream_layout(self):
        src = self.work / "switch.mkv"
        packed = (self.work / "d4-pbr-switch.dts").read_bytes()
        src.write_bytes(matroska_tracks([dts_track()], [(1, 0, packed, 0)]))
        track, = rows(self.invoke(cli, "tracks", src))
        self.assertEqual((track["channels"], track["dts_profile_option"]), (8, OBJECTS))
        frames = self.inspect(src)
        self.assertEqual([r["compatibility_fallback"] for r in frames], [True, True, False])
        self.assertEqual([len(r["signal_ids"]) for r in frames], [6, 6, 17])
        # The initial stream's partial frame was abandoned. A single
        # delay value from its first header cannot locate the first scene.
        header, first, end = rows(self.invoke(cli, "inspect", src, OBJECTS, "--dts-start-at-xll"))
        self.assertEqual((header["xll_preroll_aus"], header["xll_preroll_samples"]), (2, 1024))
        self.assertEqual(first, frames[2])
        self.assertEqual(end["frames"], 1)

    def test_object_preroll_and_seek(self):
        if not (self.caps["dts_native_hd_seek"] and self.caps["scene_adapt_bed"]):
            self.skipTest("native object seek unavailable")
        option = "--dts-start-at-xll"
        original, _ = self.render(self.raw, "5.1")
        for src, (_, windows) in self.sources.items():
            with self.subTest(source=src.name):
                pcm, report = self.render(src, "5.1", option)
                expected = b"".join(clip(original, max(a, 512), b, 6) for a, b in windows)
                self.assertTrue(pcm == expected, "object audio changed after initial preroll")
                frames = [r for r in report if r["type"] == "frame"]
                self.assertEqual((frames[0]["au"], frames[0]["start_sample"]), (1, 512))
                self.assertEqual([r["au"] for r in frames if r["hd_core_residual"]], [2])
                schedule = self.work / "origin.tsv"
                schedule.write_text("505 27\n0 33\n1000 220\n0 33\n", encoding="ascii")
                actual, report = self.render(src, "5.1", option, "--ranges", schedule, "--interval", "512")
                self.assertEqual(actual, clip(pcm, 505, 532, 6) + clip(pcm, 0, 33, 6) +
                                 clip(pcm, 1000, 1220, 6) + clip(pcm, 0, 33, 6))
                self.assertEqual(report[0]["xll_preroll_samples"], 512)

    def test_hd_objects_start_at_lossless(self):
        if not (self.caps["dts_clone"] and self.caps["dts_hd_expanded_sources"]):
            self.skipTest("requires native checkpoints for DTS-HD Objects")
        profile = "--dts-hd-objects"
        start = "--dts-start-at-xll"
        schedule = self.work / "hd-ranges.tsv"
        cuts = [(505, 27), (0, 33), (1000, 220), (0, 33)]
        schedule.write_text("".join(f"{a} {n}\n" for a, n in cuts), encoding="ascii")
        for src in self.sources:
            with self.subTest(source=src.name):
                # The initial Core has no object scene. Explicitly consume
                # its pending XLL bytes before placing the first checkpoint.
                rejected = subprocess.run([cli, "inspect", src, profile], capture_output=True)
                self.assertEqual(rejected.returncode, 1)
                header, *frames, end = rows(self.invoke(cli, "inspect", src, profile, start))
                self.assertEqual((header["codec"], header["xll_preroll_aus"], header["xll_preroll_samples"]),
                                 ("dts_hd_objects_v1", 1, 512))
                self.assertEqual((frames[0]["au"], frames[0]["start_sample"], end["frames"]), (1, 512, 7))
                self.assertEqual([f["au"] for f in frames if f["hd_core_residual"]], [2])
                if self.caps["dts_hd_seek"] and self.caps["scene_adapt_bed"]:
                    expected, _ = self.render(src, "5.1", start)
                    actual, report = self.render(src, "5.1", start, "--ranges", schedule, "--interval", "512",
                                                 profile=profile)
                    self.assertEqual(actual, b"".join(clip(expected, a, a + n, 6) for a, n in cuts))
                    self.assertEqual([r["decoder_preroll_frames"] for r in report if r["type"] == "range"],
                                     [0] * len(cuts))

    def test_buffer_declared_before_first_split(self):
        track = hd(self.work / "d4-pbr-prefetch.dts")
        src = self.work / "ahead.mp4"
        src.write_bytes(movie(track, movie_clock=48000)[0])
        catalog, = rows(self.invoke(cli, "tracks", src))
        self.assertEqual(catalog["dts_profile_option"], OBJECTS)
        frames = self.inspect(src)
        self.assertEqual([f["au"] for f in frames if not f["compatibility_fallback"]], [0, 1, 2])
        physical = rows(self.invoke(streams, "inspect", "dts", src, "--coded-stream", "0"))
        parts = [r["assets"][0] for r in physical if "assets" in r]
        self.assertEqual(parts[0]["xll_buffer_bytes"], 65536)
        self.assertNotIn("xll_sync_offset", parts[2])
        self.assertEqual(parts[2]["xll_component_bytes"] + 100, parts[0]["xll_component_bytes"])

    def test_corrupt_object_tail_belongs_to_the_delivery_au(self):
        # Flip the metadata CRC preceding the last set of object waveforms.
        # The offset within the reassembled XLL exceeds this final packet's size.
        data = bytearray((self.work / "fragmented.mp4").read_bytes())
        data[data.rindex(bytes.fromhex("0334388c4f")) - 1] ^= 1
        src = self.work / "corrupt.mp4"
        src.write_bytes(data)
        offsets, _ = self.sources[self.work / "fragmented.mp4"]
        for opts in ((), ("--dts-start-at-xll",)):
            result = subprocess.run([cli, "inspect", src, OBJECTS, *opts], capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            error, = (json.loads(line) for line in result.stderr.splitlines() if line.startswith("{"))
            self.assertEqual((error["status"], error["au"], error["sample"], error["byte"]),
                             (-6, 7, 7 * 512, offsets[-1]))

    def test_probe_and_assignment(self):
        reference = self.inspect(self.whole)
        for src, (offsets, _) in self.sources.items():
            with self.subTest(source=src.name):
                if src != self.raw:
                    track, = rows(self.invoke(cli, "tracks", src))
                    self.assertTrue(track["codec_supported"], track)
                    self.assertEqual((track["probe"], track["dts_profile_option"], track["channels"]),
                                     ("first_lossless_access_unit", OBJECTS, 8))
                frames = self.inspect(src)
                self.assertEqual([(r["source_byte"], r["access_unit_bytes"]) for r in frames],
                                 list(zip(offsets, self.sizes)))
                self.assertEqual([(r["au"], r["start_sample"], r["sample_count"]) for r in frames],
                                 [(i, 512 * i, 512) for i in range(8)])
                if src.suffix == ".mkv":
                    self.assertEqual([(r["packet"], r["packet_offset"]) for r in frames[:2]],
                                     [(0, 0), (0, self.sizes[0])])
                first = frames[0]
                self.assertTrue(first["compatibility_fallback"])
                self.assertEqual((first["dts_profile"], first["signal_ids"], first["updates"]),
                                 (1, [1, 2, 3, 4, 5, 6], []))
                self.assertEqual([r["au"] for r in frames if r["hd_core_residual"]], [2])
                for actual, expected in zip(frames[1:], reference[1:]):
                    self.assertFalse(actual["compatibility_fallback"])
                    self.assertEqual(actual["dts_active_ids"], [0, 1, 2, 3, 4])
                    for key in ("elements", "updates", "signal_ids", "hd_position_ids", "hd_fold"):
                        self.assertEqual(actual[key], expected[key], (actual["au"], key))

    def decode(self, src, mode, *options):
        output = self.work / "bed.f32"
        stream = () if src.suffix == ".dts" else ("--coded-stream", "0")
        report = json.loads(self.invoke(streams, "decode", mode, src, output, *stream, *options))
        pcm = output.read_bytes()
        output.unlink()
        return report, pcm

    def test_preroll_rebuilds_current_core_residual(self):
        report, full = self.decode(self.whole, "dts-xll-core")
        self.assertEqual((report["channels"], report["frames"]), (8, 4096))
        for src in self.sources:
            with self.subTest(source=src.name):
                result, pcm = self.decode(src, "dts-xll-core", "--preroll", "1")
                self.assertEqual(result, dict(report, frames=3584, access_units=7, preroll_units=1))
                self.assertTrue(pcm == clip(full, 512, 4096), "XLL bed differs after preroll")

    def render(self, src, target, *options, profile=OBJECTS):
        wave = self.work / "out.wav"
        flags = () if target == "binaural" else ("--adapt-bed",)
        self.invoke(cli, "render", src, profile, "--target", target, *flags, *options, "-o", wave, "--overwrite")
        return wav_payload(wave), rows(wave.with_suffix(".wav.jsonl").read_text(encoding="utf-8"))

    def check_seek(self, target, channels):
        full, _ = self.render(self.raw, target)
        self.assertEqual(len(full), 4096 * channels * 4)
        if target != "binaural":
            # Core LFE has a direct route. Positional folds share the same
            # previous gain as the unbuffered sequence starting with AU 2.
            _, core = self.decode(self.raw, "dts-core")
            self.assertEqual([s[3] for s in iter_unpack(f"<{channels}f", clip(full, 0, 512, channels))],
                             [s[3] for s in iter_unpack("<6f", clip(core, 0, 512, 6))])
            reference, _ = self.render(self.whole, target)
            self.assertTrue(clip(full, 1024, 4096, channels) == clip(reference, 1024, 4096, channels),
                            "D4 render diverged after position history converged")
        for src, (_, windows) in self.sources.items():
            with self.subTest(source=src.name, target=target):
                expected = b"".join(clip(full, a, b, channels) for a, b in windows)
                if src != self.raw:
                    self.assertTrue(self.render(src, target)[0] == expected, "edited render mismatch")
                # Read the tail first, resume from a partial XLL checkpoint,
                # cross the edit and Core transition, then replay the residual.
                origin = windows[0][0]
                cut = windows[0][1] - origin if len(windows) > 1 else 2048
                calls = [(len(expected) // (channels * 4) - 17, 17), (1024 - origin, 73),
                         (cut - 3, 61), (510 - origin, 23), (1024 - origin, 73)]
                schedule = self.work / "ranges.txt"
                schedule.write_text("".join(f"{a} {n}\n" for a, n in calls), encoding="ascii")
                actual, report = self.render(src, target, "--ranges", schedule, "--interval", "512")
                ranges = [r for r in report if r["type"] == "range"]
                self.assertEqual(ranges[1]["checkpoint_frame"], 1024)
                self.assertEqual([r["decoder_preroll_frames"] for r in ranges], [0] * len(calls))
                self.assertEqual(actual, b"".join(clip(expected, a, a + n, channels) for a, n in calls))

    def test_speaker_seek(self):
        if not (self.caps["dts_native_hd_seek"] and self.caps["scene_adapt_bed"]):
            self.skipTest("speaker bed adaptation unavailable")
        features = self.caps["features"]
        if features["oamd_render"] or features["truehd_render"]:
            self.check_seek("7.1.4", 12)
        else:
            self.check_seek("5.1.2", 8)

    def test_binaural_seek(self):
        if not self.caps["dts_native_hd_binaural_seek"]:
            self.skipTest("binaural rendering unavailable")
        self.check_seek("binaural", 2)


if __name__ == "__main__":
    cli, streams, fixture = sys.argv[1:4]
    unittest.main(argv=[sys.argv[0], *sys.argv[4:]])
