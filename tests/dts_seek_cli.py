# SPDX-License-Identifier: Apache-2.0
"""Compare DTS-UHD range exports with the edited PCM of a sequential render."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import wav_payload, wave_planes
from dts_mp4_cli import clip, multipart_track, rows
from dts_mp4_fixture import mp4, pcm_track, track


class DtsSeekTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        caps = json.loads(subprocess.check_output([cli, "capabilities"]))
        cls.features = caps["features"]
        cls.selection = caps["dts_uhd_object_selection"]
        cls.source_index = caps["dts_uhd_source_index"]
        cls.new_points = caps["dts_uhd_new_points"]
        cls.scale = caps["dts_uhd_presentation_scale"]
        cls.presentations = caps["dts_uhd_presentation_selection"]
        cls.hoa = caps["dts_uhd_hoa"]
        cls.bed = caps["dts_uhd_bed_mask_order"]
        cls.rem_smoothing = caps["dts_uhd_rem_smoothing"]
        cls.point_rem = caps["dts_uhd_point_rem"]
        cls.point_controls = caps["dts_uhd_point_controls"]
        cls.point_geometry = caps["dts_uhd_point_geometry"]
        cls.adjustments = caps["dts_uhd_adjustments"]
        cls.static_metadata = caps["dts_uhd_static_metadata"]
        cls.playback = caps["dts_uhd_playback"]
        cls.pbr = caps["dts_uhd_pbr"]
        cls.psr = caps["psr_5_1"]
        cls.psr_auto = caps["psr_auto"]

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        subprocess.run([fixture, self.work], check=True)
        self.smooth = self.work / "smooth.dtsuhd"
        self.double = self.work / "double-rate.dtsuhd"
        self.movie = self.work / "input.mp4"
        self.ranges = self.work / "ranges.tsv"
        self.wav = self.work / "out.wav"
        self.report = self.work / "out.wav.jsonl"

    def render(self, source, target, *options):
        result = subprocess.run([cli, "render", source, "--target", target, *options,
                                 "--overwrite", "--output", self.wav], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        wave = self.wav.read_bytes()
        offset = wave.index(b"fmt ") + 8
        size, = struct.unpack_from("<I", wave, offset - 4)
        return wave[offset:offset+size], wav_payload(self.wav), rows(self.report.read_text(encoding="utf-8"))

    def compare(self, source, cuts, *options, target="5.1.2", rate=48000, seek=(), object_ids=(),
                source_index=None, scale=None, presentation=None, new_points=None, bed_order=None, adjustments=(),
                playback=None):
        options += tuple(f"--dts-object={value}" for value in object_ids)
        options += tuple("--dts-adjust=" + ",".join(map(str, values)) for values in adjustments)
        if source_index:
            options += ("--dts-source-index", source_index)
        if new_points:
            options += ("--dts-new-points", new_points)
        if bed_order:
            options += ("--dts-bed-order", bed_order)
        if scale:
            options += ("--dts-scale", scale)
        if presentation is not None:
            options += ("--dts-uhd-presentation", str(presentation))
        if playback:
            loudness, drc = playback
            options += ("--dts-target-loudness", str(loudness), "--dts-drc", drc)
        fmt, pcm, sequential = self.render(source, target, *options)
        channels = 2 if target == "binaural" else sum(map(int, target.split(".")))
        self.assertEqual(struct.unpack_from("<HI", fmt, 2), (channels, rate))
        self.assertEqual(len(pcm), sequential[-1]["exported_samples"] * channels * 4)
        lines = [f"{start}\t{count}" if i else f"{start} {count}" for i, (start, count) in enumerate(cuts)]
        self.ranges.write_text("\n".join(lines), encoding="ascii")
        actual_fmt, actual, report = self.render(source, target, *options, "--ranges", self.ranges, *seek)
        if playback:
            self.assertEqual(sequential[0]["dts_playback"],
                             dict(profile="ooa_dts_uhd_v1", target_loudness=loudness, drc=drc))
            self.assertEqual([r["dts_playback"] for r in report if "dts_playback" in r], [sequential[0]["dts_playback"]])
            self.assertTrue(any(r["dts_playback"]["drc_status"] == "applied"
                                for r in sequential if r["type"] == "frame"))
        for header in (sequential[0], report[0]):
            self.assertEqual(header.get("dts_object_ids"), list(object_ids) or None)
            self.assertEqual(header.get("dts_adjustments"),
                             [dict(object_id=n, gain_db=g, azimuth_delta=az, elevation_delta=el)
                              for n, g, az, el in adjustments] or None)
            self.assertEqual(header.get("dts_source_index"), source_index)
            self.assertEqual(header.get("dts_new_points"), new_points)
            self.assertEqual(header.get("dts_bed_order"), bed_order)
            self.assertEqual(header.get("dts_scale"), scale)
            self.assertEqual(header.get("dts_uhd_presentation"), presentation)
        self.assertEqual(actual_fmt, fmt)
        requests = [row for row in report if row["type"] == "range"]
        self.assertEqual([(r["start"], r["count"]) for r in requests], cuts)
        end = report[-1]
        self.assertEqual((end["type"], end["exported_samples"]), ("end", sum(n for _, n in cuts)))
        self.assertEqual(len(actual), end["exported_samples"] * channels * 4)
        offset = 0
        for row in requests:
            start, count = row["start"], row["count"]
            self.assertEqual(clip(actual, offset, offset + count, channels),
                             clip(pcm, start, start + count, channels), f"range {start} + {count}")
            offset += count
        return requests, end["checkpoints"]

    def test_psr_virtual_points_in_fragmented_mp4_ranges(self):
        if not self.psr:
            self.skipTest("requires PSR 5.1 rendering")
        subprocess.run([fixture, self.work, "--psr"], check=True)
        points = track(self.work / "psr-virtual.dtsuhd")
        data, _ = mp4(pcm_track(), points, fragmented=True, fragment_size=2)
        self.movie.write_bytes(data)
        for target in ("5.1", "7.1", "5.1.4", "7.1.4"):
            if target != "5.1" and not self.psr_auto:
                continue
            panner = "psr-5.1" if target == "5.1" else "psr-auto"
            with self.subTest(target=target):
                self.compare(self.movie, [(3071, 513), (511, 514), (0, 1), (4095, 1)],
                             "--stream", "1", "--dts-panner", panner, target=target, object_ids=(7,),
                             seek=("--interval", "512"))
                report = rows(self.report.read_text(encoding="utf-8"))
                self.assertEqual(report[0]["dts_panner"], panner)

    def test_raw_predictive_history_and_budget(self):
        # Repeating the same sync + predictive pair retains object gain history.
        raw = self.work / "repeated.dtsuhd"
        raw.write_bytes(self.smooth.read_bytes() * 12)
        cuts = [(12287, 1), (511, 514), (0, 1), (7168, 531), (511, 514), (12031, 257)]
        for limit in (1, 3, 32):
            with self.subTest(limit=limit):
                requests, saved = self.compare(raw, cuts, seek=("--interval", "512", "--max-checkpoints", str(limit)))
                self.assertLessEqual(saved, limit)
                self.assertLessEqual(len({r["checkpoint_frame"] for r in requests}), saved)
                for r in requests:
                    point = r["checkpoint_frame"]
                    self.assertEqual(r["preroll_frames"], r["start"] - point)
                    self.assertGreater(r["bytes_read"], 0)
                    if limit == 1:
                        self.assertEqual(point, 0)
                    elif limit == 32:
                        self.assertEqual(point, r["start"] // 512 * 512)
                if limit > 1:
                    self.assertGreater(requests[0]["checkpoint_frame"], 0)
                    self.assertLess(requests[0]["bytes_read"], raw.stat().st_size)

    def test_interleaved_edits_and_source_checkpoints(self):
        # Movie clock 90 kHz. The 48 kHz edits select [2,59), [4612,4741)
        # and [8064,8192). The 96 kHz edits select [386,3458), [32256,32768).
        smooth = track(self.smooth, repeat=8, clock=96000, edits=((3, 107), (9223, 241), (16128, 240)), edit_version=1)
        double = track(self.double, repeat=8, edits=((193, 2880), (16128, 480)))
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, _ = mp4(pcm_track(), smooth, double, fragmented=fragmented, fragment_size=2)
                self.movie.write_bytes(data)
                cuts = [(57, 1), (56, 143), (313, 1), (0, 57), (186, 128)]
                requests, _ = self.compare(self.movie, cuts, "--stream", "1", seek=("--interval", "512"))
                self.assertEqual([r["checkpoint_frame"] for r in requests], [4608, 0, 7680, 0, 7680])
                self.assertEqual((requests[0]["preroll_frames"], requests[0]["bytes_read"]),
                                 (4, len(smooth.samples[9])))
                cuts = [(3072, 512), (3071, 2), (0, 12), (3583, 1)]
                requests, _ = self.compare(self.movie, cuts, "--stream", "2", rate=96000, seek=("--interval", "2048"))
                self.assertEqual([r["checkpoint_frame"] for r in requests], [30720, 2048, 0, 30720])
                self.assertEqual((requests[0]["preroll_frames"], requests[0]["bytes_read"]),
                                 (1536, len(double.samples[-1])))

    def test_group_switches_and_point_reentry(self):
        # Each checkpoint below follows a predictive update. The first
        # requested cut begins at a point re-entry or group mask change.
        grouped = track(self.work / "groups.dtsuhd", repeat=2)
        data, _ = mp4(pcm_track(), grouped, fragmented=True, fragment_size=4)
        self.movie.write_bytes(data)
        for target in ("5.1.2", "binaural"):
            if target == "binaural" and not self.features["scene_binaural"]:
                continue
            with self.subTest(target=target):
                requests, _ = self.compare(self.movie, [(1536, 512), (2540, 211), (512, 128), (0, 4096)],
                                           "--stream", "1", target=target, seek=("--interval", "512"))
                self.assertEqual(requests[0]["checkpoint_frame"], 1536)
                requests, _ = self.compare(self.work / "point-activity.dtsuhd",
                                           [(4096, 512), (1900, 3072), (511, 514), (6143, 1)],
                                           target=target, seek=("--interval", "2048"))
                self.assertEqual(requests[0]["checkpoint_frame"], 4096)

    def test_selection_in_raw_and_edited_movie_checkpoints(self):
        raw = self.work / "groups.dtsuhd"
        if not self.selection:
            self.ranges.write_text("0 512\n", encoding="ascii")
            self.reject("render", raw, "--target", "5.1.2", "--dts-object", "7",
                        "--ranges", self.ranges, "--output", self.wav)
            return
        # At 90 kHz these edits copy [384,896) and [1536,2048).
        grouped = track(raw, edits=((384, 960), (1536, 960)))
        settings = ("--interval", "512")
        for ids in ((7, 11), (255,), (0,)):
            with self.subTest(ids=ids):
                self.compare(raw, [(384, 512), (1536, 512)], object_ids=ids, seek=settings)
                edited = wav_payload(self.wav)
                self.assertEqual(any(any(p) for p in wave_planes(self.wav)), ids != (0,))
                for fragmented in (False, True):
                    data, _ = mp4(pcm_track(), grouped, fragmented=fragmented)
                    self.movie.write_bytes(data)
                    requests, _ = self.compare(self.movie, [(512, 512), (511, 2), (0, 1024)],
                                               "--stream", "1", object_ids=ids, seek=settings)
                    self.assertEqual(requests[0]["checkpoint_frame"], 1536)
                    self.assertEqual(clip(wav_payload(self.wav), 514, 1538), edited)

    def test_source_index_across_sync_and_predictive_checkpoints(self):
        if not self.source_index:
            self.skipTest("requires source index selection")
        raw = self.work / "index-ambiguous.dtsuhd"
        # Copy [384,896) and [2048,3072). The second sync occurs inside
        # the omitted interval and must retain the supplied width convention.
        edited = track(raw, repeat=2, edits=((384, 960), (2048, 1920)))
        self.movie.write_bytes(mp4(pcm_track(), edited, fragmented=True, fragment_size=3)[0])
        self.ranges.write_text("0 1\n", encoding="ascii")
        self.reject("render", raw, "--target", "5.1.2", "--ranges", self.ranges, "-o", self.wav)
        cuts = [(1024, 137), (511, 2), (1535, 1), (0, 1536), (1024, 137)]
        settings = ("--interval", "512")
        for mode in ("count", "last-index"):
            with self.subTest(mode=mode):
                ranges, _ = self.compare(raw, cuts, source_index=mode, seek=settings)
                self.assertEqual(ranges[0]["checkpoint_frame"], 1024)
                ranges, _ = self.compare(self.movie, cuts, "--stream", "1", object_ids=(7,),
                                         source_index=mode, seek=settings)
                self.assertEqual([r["checkpoint_frame"] for r in ranges], [2560, 512, 2560, 0, 2560])

    def compare_edited_to_raw(self, raw, edited, cuts, first_checkpoint, scale=None, *,
                              object_ids=(), presentation=None, fragment_size=4, new_points=None, bed_order=None,
                              adjustments=(), playback=None):
        # Apply the edit and range cuts to the raw render on a shared 48 kHz clock.
        options = dict(presentation=presentation, object_ids=object_ids, scale=scale,
                       new_points=new_points, bed_order=bed_order, adjustments=adjustments, playback=playback,
                       seek=("--interval", "512"))
        for target, channels in (("5.1.2", 8), ("binaural", 2)):
            if target == "binaural" and not self.features["scene_binaural"]:
                continue
            self.compare(raw, list(edited.edits), target=target, **options)
            expected = wav_payload(self.wav)
            for fragmented in (False, True):
                with self.subTest(target=target, fragmented=fragmented):
                    data, _ = mp4(pcm_track(), edited, movie_clock=48000,
                                  fragmented=fragmented, fragment_size=fragment_size)
                    self.movie.write_bytes(data)
                    requests, _ = self.compare(self.movie, cuts, "--stream", "1", target=target,
                                               source_index="count", **options)
                    self.assertEqual(requests[0]["checkpoint_frame"], first_checkpoint)
                    self.assertEqual(wav_payload(self.wav),
                                     b"".join(clip(expected, a, a + n, channels) for a, n in cuts))

    def test_static_metadata_checkpoints_and_reuse(self):
        if not self.static_metadata:
            self.skipTest("requires DTS-UHD static metadata")
        raw = self.work / "static.dtsuhd"
        # AU 2 reuses the preceding set. AU 4 starts an extended set in a
        # second fragment. Restore AU 5 with only its first packet buffered.
        edited = track(raw, waveforms=1, edits=((896, 2560), (4224, 2816)))
        cuts = [(3456, 1025), (1151, 2), (2559, 2), (0, 5376), (3456, 1025)]
        self.compare_edited_to_raw(raw, edited, cuts, 5120, fragment_size=4,
                                   playback=(-27, "low") if self.playback else None)

    def test_uhd_playback_smoothing_checkpoint_after_resync(self):
        if not self.playback:
            self.skipTest("requires DTS-UHD playback levels")
        # The second sync changes the measurement. Read AU 7 with a fully
        # primed detector, jump back across sync, then restore it again.
        raw = self.work / "playback.dtsuhd"
        edited = track(raw, waveforms=1, edits=((1024, 2048), (3584, 4608)))
        cuts = [(5632, 1024), (2559, 2), (2047, 4), (0, 6656), (5632, 1024)]
        self.compare_edited_to_raw(raw, edited, cuts, 7168, playback=(-27, "low"),
                                   adjustments=((7, 2.5, 15, 0),))

    def test_adjusted_object_checkpoints_across_edits(self):
        if not self.adjustments:
            self.skipTest("requires DTS-UHD object adjustments")
        raw = self.work / "repeated.dtsuhd"
        raw.write_bytes((self.work / "interaction.dtsuhd").read_bytes() * 2)
        # Each fragment begins with sync and two predicted AUs. Seek to
        # the last predicted AU first, then cross the edit boundary.
        edited = track(raw, waveforms=1, edits=((1280, 512), (5248, 768)))
        cuts = [(512, 128), (511, 2), (0, 1280), (512, 128)]
        self.compare_edited_to_raw(raw, edited, cuts, 5120, object_ids=(7,), fragment_size=3,
                                   adjustments=((7, -6.5, -30, 15),))

    def test_validate_entry_before_attempting_stereo_routing(self):
        if not self.bed:
            self.skipTest("requires DTS-UHD channel beds")
        # A centre-only bed has no route to strict stereo. Its contradictory
        # channelcount must be diagnosed at the same byte with either reader.
        bad = track(self.work / "bed-10.dtsuhd", waveforms=2, representation=0, channel_mask=1)
        self.ranges.write_text("0 1\n", encoding="ascii")
        for fragmented in (False, True):
            data, offsets = mp4(bad, fragmented=fragmented)
            self.movie.write_bytes(data)
            for action in (("inspect", self.movie),
                           ("render", self.movie, "--target", "2.0", "--ranges", self.ranges, "-o", self.wav)):
                error = self.reject(*action)
                self.assertIn(f"disagrees with udts at byte {offsets[0][0]}", error)

    def test_uhd_bed_order_and_stereo_exception_checkpoints(self):
        self.ranges.write_text("0 1\n", encoding="ascii")
        if not self.bed:
            self.reject("render", self.smooth, "--target", "2.0", "--ranges", self.ranges,
                        "--dts-bed-order", "mask", "-o", self.wav)
            return
        # Restore AU 1 with the reversed matrix. Smoothed cases switch
        # to a sparse target at sample 1536 and stop smoothing at 2048.
        cuts = [(1024, 768), (511, 3), (1535, 3), (2047, 3), (2559, 2), (0, 3072), (1024, 768)]
        names = ["bed", "bed-rem", "hoa-rem"]
        if self.rem_smoothing:
            names.extend(("bed-smooth", "hoa-smooth"))
        for name in names:
            with self.subTest(name=name):
                path = self.work / f"{name}.dtsuhd"
                options = ("--adapt-bed",) if name == "bed" else ()
                order = "mask" if name.startswith("bed") else None
                requests = cuts
                if name.endswith("-smooth"):
                    path.write_bytes(path.read_bytes() * 2)
                    requests = [(3072, 64), (3071, 514), *cuts, (4096, 777), (3072, 64)]
                ranges, _ = self.compare(path, requests, *options, target="2.0",
                                         bed_order=order, seek=("--interval", "1024"))
                self.assertEqual(ranges[0]["checkpoint_frame"], requests[0][0])
                expected = wav_payload(self.wav)
                t = track(path, waveforms=6, representation=0, channel_mask=0x3f) if order else track(path, representation=4)
                self.movie.write_bytes(mp4(t, fragmented=True, fragment_size=3)[0])
                self.compare(self.movie, requests, *options, target="2.0", bed_order=order)
                self.assertEqual(wav_payload(self.wav), expected)

        raw = self.work / "repeated.dtsuhd"
        raw.write_bytes((self.work / "bed-rem.dtsuhd").read_bytes() * 2)
        edited = track(raw, waveforms=6, representation=0, channel_mask=0x3f,
                       edits=((384, 1152), (2560, 2048), (5376, 768)))
        cuts = [(2688, 448), (127, 2), (1151, 2), (1663, 513), (3199, 2), (0, 3968), (2688, 448)]
        self.compare_edited_to_raw(raw, edited, cuts, 4096, bed_order="mask", fragment_size=3)

        self.movie.write_bytes(mp4(track(raw, waveforms=6, representation=0, channel_mask=0x627))[0])
        self.reject("render", self.movie, "--target", "5.1.2", "--dts-bed-order", "mask",
                    "--ranges", self.ranges, "-o", self.wav, "--overwrite")

    def test_uhd_point_mix_checkpoints_at_panner_handoffs(self):
        if not self.point_rem:
            self.skipTest("requires UHD point rendering exceptions")
        # The first cut starts just after the return to the stereo matrix.
        # Other cuts span both handoffs and the next fragment's sync.
        cuts = [(2048, 512), (1535, 3), (2047, 3), (3071, 513), (1024, 1025), (0, 6144), (2048, 512)]
        for name, count in (("point-rem", 2), ("multipoint-rem-smooth", 1)):
            raw = self.work / f"{name}.dtsuhd"
            raw.write_bytes(raw.read_bytes() * 2)
            stream = track(raw, waveforms=count)
            self.movie.write_bytes(mp4(pcm_track(), stream, fragmented=True, fragment_size=3)[0])
            for target in ("2.0", "5.1"):
                with self.subTest(stream=name, target=target):
                    settings = ("--interval", "1024")
                    self.compare(raw, cuts, target=target, object_ids=(7,), seek=settings)
                    expected = wav_payload(self.wav)
                    requests, _ = self.compare(self.movie, cuts, "--stream", "1", target=target, seek=settings)
                    self.assertEqual(requests[0]["checkpoint_frame"], 2048)
                    self.assertEqual(wav_payload(self.wav), expected)

    def test_uhd_point_controls_across_sync_and_edits(self):
        if not self.point_controls:
            self.skipTest("requires UHD point controls")
        # At the next sync the same waveform changes from a spreading
        # point to three snapping points. Cut through both kinds of update.
        raw = self.work / "spatial.dtsuhd"
        raw.write_bytes((self.work / "enhanced-arc.dtsuhd").read_bytes()
                        + (self.work / "enhanced-multi.dtsuhd").read_bytes())
        edited = track(raw, waveforms=1, edits=((384, 1536), (2048, 1536), (4096, 1024)))
        cuts = [(3072, 512), (127, 2), (1535, 2), (2559, 2), (3583, 2), (0, 4096), (3072, 512)]
        self.compare_edited_to_raw(raw, edited, cuts, 4096, object_ids=(7,), fragment_size=3)

    def test_uhd_screen_to_radius_at_sync(self):
        if not self.point_geometry:
            self.skipTest("requires UHD point geometry")
        # Reuse the same element ID at sync. The saved state must drop the
        # screen and carry both radial endpoints through the next edits.
        raw = self.work / "geometry.dtsuhd"
        raw.write_bytes((self.work / "geometry-screen.dtsuhd").read_bytes()
                        + (self.work / "geometry-radial.dtsuhd").read_bytes())
        edited = track(raw, waveforms=1, edits=((384, 1536), (3072, 1536), (5120, 3072)))
        cuts = [(3072, 512), (127, 2), (2559, 2), (4095, 2), (4607, 2), (5119, 2), (0, 6144), (3072, 512)]
        self.compare_edited_to_raw(raw, edited, cuts, 5120, object_ids=(7,), fragment_size=4)

    def test_uhd_playback_screen_checkpoint(self):
        if not self.point_geometry:
            self.skipTest("requires UHD point geometry")
        source = self.work / "geometry-screen.dtsuhd"
        cuts = [(2816, 512), (510, 7), (1023, 3), (0, 4096), (2816, 512)]
        for target in ("5.1.2", "binaural"):
            if target == "binaural" and not self.features["scene_binaural"]:
                continue
            for screen in ("none", "88,1.85,12,0"):
                with self.subTest(screen=screen, target=target):
                    self.compare(source, cuts, "--dts-screen", screen, target=target, seek=("--interval", "512"))
                    header = rows(self.report.read_text(encoding="utf-8"))[0]
                    if screen == "none":
                        self.assertIsNone(header["dts_screen"])
                    else:
                        self.assertEqual(header["dts_screen"]["azimuth"], 12)

    def test_ambix_gain_and_shared_waveform_across_edits(self):
        if not self.hoa:
            self.skipTest("requires DTS-UHD AmbiX")
        raw = self.work / "repeated.dtsuhd"
        raw.write_bytes((self.work / "hoa-matrix.dtsuhd").read_bytes() * 2)
        # Restore adapter coefficients, inherited gain and the independent
        # point on waveform 0. The default presentation remains HOA only.
        edited = track(raw, representation=4, edits=((384, 1152), (2560, 2048), (5376, 768)))
        cuts = [(2688, 448), (127, 2), (1151, 2), (1663, 513), (3199, 2), (0, 3968), (2688, 448)]
        self.compare_edited_to_raw(raw, edited, cuts, 4096, object_ids=(7, 11), fragment_size=3)

        # A pure soundfield followed by a field plus one point must be
        # declared as mixed. Verify even the AUs outside a requested cut.
        raw.write_bytes((self.work / "hoa.dtsuhd").read_bytes() + (self.work / "hoa-mixed.dtsuhd").read_bytes())
        self.movie.write_bytes(mp4(track(raw, waveforms=4, representation=7), fragmented=True, fragment_size=3)[0])
        self.compare(self.movie, [(3071, 2), (0, 1)], presentation=0)
        self.movie.write_bytes(mp4(track(raw, waveforms=4, representation=4), fragmented=True, fragment_size=3)[0])
        self.ranges.write_text("0 1\n", encoding="ascii")
        self.reject("render", self.movie, "--target", "5.1.2", "--ranges", self.ranges, "-o", self.wav, "--overwrite")

    def test_new_points_across_birth_inactivity_and_sync(self):
        self.ranges.write_text("0 1\n", encoding="ascii")
        args = ("--target", "5.1.2", "--ranges", self.ranges, "-o", self.wav)
        if not self.new_points:
            self.reject("render", self.smooth, "--dts-new-points", "point-start", *args)
            return
        # Births at edited frames 128 and 1152, reduced activity at 1664,
        # mirrored return at 2048, and the second sync at 3072.
        edits = ((384, 1792), (2816, 2560), (6016, 2176))
        cuts = [(2048, 320), (127, 2), (1151, 2), (1663, 4), (1791, 2), (3071, 3),
                (3583, 2), (4351, 2), (0, 6528), (2048, 320)]
        raw = self.work / "repeated.dtsuhd"
        for name, mode in (("defaults", "object-defaults"), ("start", "point-start")):
            with self.subTest(mode=mode):
                raw.write_bytes((self.work / f"new-points-{name}.dtsuhd").read_bytes() * 2)
                self.reject("render", raw, "--dts-new-points", "strict", "--overwrite", *args)
                self.compare_edited_to_raw(raw, track(raw, edits=edits), cuts, 3072, "table-25",
                                           object_ids=(7,), new_points=mode)

    def test_multipart_track_matches_single_chunk_ranges(self):
        if not self.presentations:
            self.skipTest("requires the UHD presentation directory")
        reference = self.work / "control.dtsuhd"
        reference.write_bytes((self.work / "parts-reference.dtsuhd").read_bytes() * 2)
        # The second sync at edited frame 1792 removes dynamic object 41.
        # It returns at frame 2304. Static object 16 spans both transitions.
        edits = ((128, 768), (1024, 1728), (3072, 1024))
        edited = multipart_track(self.work / "parts.dtsuhd", repeat=2, edits=edits)
        cuts = [(2304, 128), (383, 3), (1791, 514), (767, 2), (2495, 2), (0, 3520), (2304, 128)]
        self.compare_edited_to_raw(reference, edited, cuts, 2560, object_ids=(16, 41))

    def test_checkpoint_before_late_presentation_reentry(self):
        if not self.presentations:
            self.skipTest("requires presentation selection")
        raw = self.work / "repeated.dtsuhd"
        raw.write_bytes((self.work / "late.dtsuhd").read_bytes() * 2)
        # Group 224 inherits the sync scale and a predictive position
        # update. Restore directly before its first appearance in fragment 2.
        edited = track(raw, presentations=3, edits=((256, 1600), (2080, 1536), (3904, 2240)))
        cuts = [(3328, 512), (767, 512), (1599, 2), (2079, 513), (3135, 2), (0, 5376), (3328, 512)]
        self.compare_edited_to_raw(raw, edited, cuts, 4096, "table-25", object_ids=(224,), fragment_size=6)

    def test_presentation_selection_survives_checkpoints_and_new_sync(self):
        self.ranges.write_text("0 1\n", encoding="ascii")
        args = ("--target", "5.1.2", "--ranges", self.ranges, "-o", self.wav)
        if not self.presentations:
            self.reject("render", self.smooth, "--dts-uhd-presentation", "0", *args)
            return
        raw = self.work / "presentation-scales.dtsuhd"
        self.reject("render", raw, "--dts-uhd-presentation", "2", "--dts-scale", "table-25", *args)
        self.movie.write_bytes(mp4(track(raw, presentations=2))[0])
        self.reject("render", self.movie, "--dts-uhd-presentation", "1", "--dts-scale", "table-25", *args)
        # Edits join at 1024 and 2304. The middle edit crosses the second
        # sync at output frame 1280. The last starts on a predictive AU.
        double = self.work / "repeated.dtsuhd"
        double.write_bytes(raw.read_bytes() * 2)
        edits = ((384, 1024), (1792, 1280), (3584, 512))
        edited = track(double, presentations=3, edits=edits)
        cuts = [(2304, 512), (1279, 3), (1023, 2), (0, 2816), (2303, 2), (1279, 3)]
        for ordinal in (0, 1):
            with self.subTest(ordinal=ordinal):
                self.compare_edited_to_raw(double, edited, cuts, 3584, "table-25", presentation=ordinal)

    def test_scale_changes_across_edits_and_predictive_checkpoints(self):
        raw = self.work / "scales-smooth.dtsuhd"
        self.ranges.write_text("0 1\n", encoding="ascii")
        self.reject("render", raw, "--target", "5.1.2", "--ranges", self.ranges, "-o", self.wav)
        if not self.scale:
            self.reject("render", self.smooth, "--target", "5.1.2", "--dts-scale", "table-25",
                        "--ranges", self.ranges, "-o", self.wav)
            return
        # The edits retain changes in the stereo and seven-channel codes
        # at edited frames 544 and 1280. Frame 2048 clears the table.
        edits = ((480, 1024), (3840, 768), (15104, 1280))
        edited = track(raw, edits=edits)
        cuts = [(2047, 14), (1023, 2), (543, 4), (1279, 13), (3071, 1), (1791, 11), (1279, 13)]
        for mode in ("table-25", "text-19"):
            with self.subTest(mode=mode):
                self.compare_edited_to_raw(raw, edited, cuts, 14848, mode, object_ids=(7,))

    def test_binaural_history_and_delayed_tail(self):
        if not self.features["scene_binaural"]:
            self.skipTest("scene binaural renderer unavailable")
        # Keep the last 512 frames, including the 255 delayed samples at EOF.
        edited = track(self.smooth, repeat=12, edits=((543, 960), (11776, 960)))
        self.movie.write_bytes(mp4(edited, fragmented=True, fragment_size=2)[0])
        cuts = [(1023, 1), (511, 260), (512, 512), (769, 255), (0, 1), (1023, 1)]
        for filters in ((), ("--binaural-filters", "oar-direct")):
            with self.subTest(filters=filters):
                requests, _ = self.compare(self.movie, cuts, *filters, target="binaural", seek=("--interval", "1024"))
                self.assertGreater(requests[0]["checkpoint_frame"], 0)
                if not self.selection:
                    continue
                # Restore only object 7, including its accumulated filter history.
                full_mix = wav_payload(self.wav)
                self.compare(self.movie, cuts, *filters, target="binaural", seek=("--interval", "1024"),
                             object_ids=(7,))
                self.assertNotEqual(wav_payload(self.wav), full_mix)

    def test_default_options_and_stereo(self):
        self.compare(self.double, [(2047, 3), (4095, 1), (0, 4096)], target="2.0", rate=96000)

    def test_uhd_pbr_checkpoint_and_filter_history(self):
        if not self.pbr:
            self.skipTest("requires DTS-UHD PBR")
        # AU 3 starts with 512 bytes already buffered. The first edit ends
        # within that AU, the last ends exactly at the end of the filter input.
        raw = self.work / "objects-pbr.dtsuhd"
        edited = track(raw, edits=((192, 1536), (2376, 1720)))
        cuts = [(1344, 64), (320, 300), (1343, 3), (1535, 2), (3255, 1), (0, 3256), (1344, 64)]
        self.compare_edited_to_raw(raw, edited, cuts, 1536, fragment_size=2)
        # The final packet carries only the last DWORD of a 192 kHz AU.
        requests, _ = self.compare(self.work / "objects-192000-pbr.dtsuhd",
                                   [(14336, 2048), (6143, 2), (8191, 3), (0, 16384), (14336, 2048)],
                                   rate=192000, seek=("--interval", "2048"))
        self.assertEqual(requests[0]["checkpoint_frame"], 14336)

    def test_uhd_pbr_cut_during_and_after_acquisition(self):
        if not self.pbr:
            self.skipTest("requires DTS-UHD PBR")
        path = self.work / "objects-pbr.dtsuhd"
        audio = track(path)
        self.ranges.write_text("0 1\n", encoding="ascii")
        cut = self.work / "cut.dtsuhd"
        for n in (1, 3):
            cut.write_bytes(b"".join(audio.samples[:n]))
            self.reject("render", cut, "--target", "5.1", "-o", self.wav, "--ranges", self.ranges)
        # AU 6 prefetches most of AU 7. No extra samples belong to this cut.
        cut.write_bytes(b"".join(audio.samples[:7]))
        _, full, _ = self.render(path, "5.1.2")
        self.compare(cut, [(0, 3584)])
        self.assertEqual(wav_payload(self.wav), clip(full, 0, 3584))

    def test_fourfold_rate_checkpoints_and_edited_movie(self):
        # The 32 kHz base clock is available only on elementary input.
        self.compare(self.work / "objects-128000.dtsuhd", [(2048, 2048), (2047, 2), (0, 1)], rate=128000,
                     seek=("--interval", "2048"))
        for rate in (176400, 192000):
            raw = self.work / f"objects-{rate}.dtsuhd"
            audio = track(raw, repeat=2, edits=((480, 384), (1516, 2128)))
            # Edit starts use the base clock. Lengths use the PCM movie
            # clock. Both edits cross from a sync into a predicted frame.
            repeated = self.work / "repeated.dtsuhd"
            repeated.write_bytes(raw.read_bytes() * 2)
            self.compare(repeated, [(1920, 384), (6064, 2128)], rate=rate, seek=("--interval", "2048"))
            expected = wav_payload(self.wav)
            cuts = [(464, 2048), (383, 2), (0, 2512), (2511, 1)]
            for fragmented in (False, True):
                with self.subTest(rate=rate, fragmented=fragmented):
                    data, _ = mp4(pcm_track(), audio, movie_clock=rate, fragmented=fragmented, fragment_size=2)
                    self.movie.write_bytes(data)
                    requests, _ = self.compare(self.movie, cuts, "--stream", "1", rate=rate, seek=("--interval", "2048"))
                    self.assertEqual(requests[0]["checkpoint_frame"], 6144)
                    self.assertEqual(wav_payload(self.wav), b"".join(clip(expected, a, a + n) for a, n in cuts))

    def test_fourfold_rate_full_length_access_unit(self):
        raw = self.work / "objects-192000-long.dtsuhd"
        cuts = [(16383, 1), (2047, 2), (0, 16384)]
        self.compare(raw, cuts, rate=192000)
        expected = wav_payload(self.wav)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                self.movie.write_bytes(mp4(track(raw), fragmented=fragmented)[0])
                self.compare(self.movie, cuts, rate=192000)
                self.assertEqual(wav_payload(self.wav), expected)

    def reject(self, *args):
        before = {p: p.read_bytes() for p in self.work.iterdir()}
        result = subprocess.run([cli, *args], capture_output=True, text=True)
        self.assertIn(result.returncode, (1, 2), (args, result.stderr))
        self.assertEqual({p: p.read_bytes() for p in self.work.iterdir()}, before)
        return result.stderr

    def test_reject_invalid_ranges_and_preserve_outputs(self):
        # Only 448 samples are visible, even though the source contains 1024.
        data, offsets = mp4(track(self.smooth, edits=((64, 840),)))
        self.movie.write_bytes(data)
        args = ("render", self.movie, "--target", "5.1.2", "--ranges", self.ranges, "--output", self.wav)
        for schedule in ("", "1", "0 0", "-1 1", "1 -1", "0 1 2", "3x 4", "1 18446744073709551615",
                         "447 2", "448 1"):
            with self.subTest(schedule=schedule):
                self.ranges.write_text(schedule, encoding="ascii")
                self.reject(*args)
        self.render(self.movie, "5.1.2")
        self.ranges.write_text("0 1\n448 1\n", encoding="ascii")
        self.reject(*args, "--overwrite")
        self.ranges.write_text("0 1\n", encoding="ascii")
        self.reject(*args)
        data[offsets[0][-1] + 13] ^= 1  # Bad predictive metadata CRC beyond the selected edit.
        self.movie.write_bytes(data)
        self.reject(*args, "--overwrite")

    def test_ranges_file_is_protected_from_overwrite(self):
        for path in (self.wav, self.report):
            with self.subTest(path=path.name):
                path.write_text("0 1\n", encoding="ascii")
                self.reject("render", self.smooth, "--target", "2.0", "--ranges", path,
                            "--output", self.wav, "--overwrite")

    def test_option_scope(self):
        self.ranges.write_text("0 1\n", encoding="ascii")
        self.reject("inspect", self.smooth, "--ranges", self.ranges)
        args = ("render", self.smooth, "--target", "2.0", "--output", self.wav)
        for option in ("--interval", "--max-checkpoints"):
            with self.subTest(option=option):
                self.reject(*args, option, "512")
                for value in ("0", "-1"):
                    self.reject(*args, "--ranges", self.ranges, option, value)
        if self.features["joc"] and self.features["oamd_render"]:
            self.reject("render", Path(__file__).with_name("c_api_room.ec3"), "--target", "5.1",
                        "--ranges", self.ranges, "--output", self.wav)


if __name__ == "__main__":
    cli, fixture = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
