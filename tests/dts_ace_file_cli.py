# SPDX-License-Identifier: Apache-2.0
"""Native ACE delivery, binding and edited-timeline seeks through the file CLI."""
from dataclasses import replace
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

import dts_ace as ace
from cli_tests import wav_payload, wave_planes
from dts_ace_mp4 import pair, track
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import SYNC, mp4, pcm_track


DTS_UHD_ACE = 10
STEREO = ["front_left", "front_right"]
SURROUND = ["lfe", "centre", "surround_left", "surround_right", *STEREO]
ORDER = "--dts-ace-order", ",".join(SURROUND)


class AceFileTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        work = Path(tmp.name)
        self.raw = work / "audio.dtsx"
        self.movie = work / "audio.mp4"
        self.wav = work / "out.wav"
        self.report = work / "out.wav.jsonl"
        self.schedule = work / "ranges.tsv"

    def invoke(self, action, source, *options, target="2.0", reject=False):
        args = [cli, action, source, "--dts-native-ace", *options]
        if action == "render":
            args.extend(["--target", target, "--overwrite", "-o", self.wav])
        result = subprocess.run(args, capture_output=True, text=True)
        self.assertEqual(result.returncode, int(reject), (args, result.stderr))
        if reject:
            self.assertFalse(self.wav.exists() or self.report.exists())
            return result.stderr
        return rows(result.stdout if action == "inspect" else self.report.read_text(encoding="utf-8"))

    def inspect(self, source, units, offsets, *options, rate=48000, binding="unique", roles=STEREO):
        header, *rest = self.invoke("inspect", source, *options)
        self.assertEqual(header["sample_rate"], rate)
        frames = [r for r in rest if r["type"] == "frame"]
        self.assertEqual(len(frames), len(units))
        for i, (row, unit) in enumerate(zip(frames, units)):
            self.assertEqual((row["au"], row["source_byte"], row["access_unit_bytes"]), (i, offsets[i], len(unit)))
            self.assertEqual((row["start_sample"], row["sample_count"]), (i * ace.N, ace.N))
            self.assertEqual(row["sync"], unit.startswith(SYNC))
            self.assertEqual((row["dts_profile"], row["ace_lookahead_samples"]), (DTS_UHD_ACE, ace.N))
            self.assertEqual((row["ace_binding"], row["ace_coded_roles"]), (binding, roles))
            self.assertEqual(row["scene_bound"], binding != "partial")
        return header, frames

    def render(self, source, *options, rate=48000, target="2.0"):
        report = self.invoke("render", source, *options, target=target)
        segment, = (r for r in report if r["type"] == "segment")
        channels = 2 if target == "binaural" else sum(map(int, target.split(".")))
        wave = self.wav.read_bytes()
        self.assertEqual(struct.unpack_from("<HI", wave, wave.index(b"fmt ") + 10), (channels, rate))
        self.assertEqual((segment["channels"], segment["rate"]), (channels, rate))
        pcm = wav_payload(self.wav)
        self.assertEqual(len(pcm), report[-1]["exported_samples"] * channels * 4)
        return pcm, report

    def check_ranges(self, source, pcm, cuts, *options, rate=48000, target="2.0"):
        self.schedule.write_text("".join(f"{start}\t{count}\n" for start, count in cuts), encoding="ascii")
        actual, report = self.render(source, *options, "--ranges", self.schedule, "--interval", str(ace.N),
                                     rate=rate, target=target)
        channels = 2 if target == "binaural" else sum(map(int, target.split(".")))
        self.assertEqual(report[0]["edited_samples"], len(pcm) // (4 * channels))
        requests = [r for r in report if r["type"] == "range"]
        self.assertEqual([(r["start"], r["count"]) for r in requests], cuts)
        expected = b"".join(clip(pcm, start, start + count, channels) for start, count in cuts)
        self.assertTrue(actual == expected, f"range PCM mismatch for {source.name}, cuts {cuts}")
        return requests

    def check_stereo_tones(self, count):
        planes = wave_planes(self.wav)
        for i, values in enumerate(ace.expected(True, count)):
            ace.compare(planes[i], values, STEREO[i])

    def reject_render(self, source, *options, target="2.0"):
        # Even a first-sample request must validate the complete index.
        self.schedule.write_text("0 1\n", encoding="ascii")
        self.invoke("render", source, *options, target=target, reject=True)
        self.invoke("render", source, *options, "--ranges", self.schedule, target=target, reject=True)

    def test_raw_lookahead_and_drain(self):
        for rate, count, prediction in ((48000, 1, None), (48000, 2, "uniform11"), (44100, 2, "unary21")):
            with self.subTest(rate=rate, count=count):
                first = ace.frame(ace.spectral(True, False), True, rate=rate)
                delta = "001" if prediction == "unary21" else "000"
                second = ace.frame(ace.spectral(True, True, delta=delta), True, sync=False)
                units = (first, second)[:count]
                self.raw.write_bytes(b"".join(units))
                options = ("--dts-ace-prediction", prediction) if prediction else ()
                self.inspect(self.raw, units, [0, len(first)], *options, rate=rate)
                pcm, _ = self.render(self.raw, *options, rate=rate)
                self.check_stereo_tones(count)
                cuts = [(count * ace.N - 1, 1), (0, 1)]
                if count == 2:
                    cuts.append((ace.N - 1, 2))
                self.check_ranges(self.raw, pcm, cuts, *options, rate=rate)

    def test_prediction_bit_budget(self):
        # The uniform11 delta in this pair consumes three bits. Reading it
        # as unary21 leaves insufficient space for the spectral pulses.
        self.raw.write_bytes(b"".join(pair()))
        self.reject_render(self.raw, "--dts-ace-prediction", "unary21")

    def test_single_sample_movies(self):
        # Both the sequential reader and the range index deliver this AU at EOF.
        units = pair()[:1]
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = mp4(track(units, 6), fragmented=fragmented)
                self.movie.write_bytes(data)
                self.inspect(self.movie, units, offsets[0])
                pcm, _ = self.render(self.movie)
                self.check_stereo_tones(1)
                self.check_ranges(self.movie, pcm, [(ace.N - 1, 1), (0, 1)])

    def test_edited_movies(self):
        # The doubled media clock and 90 kHz movie clock select PCM
        # [1011, 1068) and [2028, 4096), including the last drain sample.
        for profile, rate in ((2, 48000), (3, 48000), (3, 44100)):
            with self.subTest(profile=profile, rate=rate):
                self.check_edited_movies(profile, rate)

    def test_edited_binaural_lookahead(self):
        caps = json.loads(subprocess.check_output([cli, "capabilities"]))
        if not caps["features"]["scene_binaural"]:
            self.skipTest("requires the scene binaural renderer")
        # The filter tail supplies the final edited samples after delay
        # compensation. ACE itself contributes one AU of lookahead only.
        for profile in (2, 3):
            with self.subTest(profile=profile):
                self.check_edited_movies(profile, 48000, target="binaural")

    def check_edited_movies(self, profile, rate, target="2.0"):
        units = pair(rate=rate) + (ace.frame(ace.spectral(True, False, 1), True, rate=rate),
                                   ace.frame(ace.spectral(True, True, 1), True, sync=False))
        edits = ((2021, 107), (4055, 3877)) if rate == 48000 else ((2021, 116), (4055, 4221))
        source = replace(track(units, 6, 2 * rate, profile=profile, rate=rate), edits=edits)
        self.raw.write_bytes(b"".join(units))
        full, sequence = self.render(self.raw, rate=rate, target=target)
        if target == "binaural":
            segment, = (r for r in sequence if r["type"] == "segment")
            self.assertEqual((segment["delay_samples"], segment["delay_compensated"]), (255, True))
            self.assertTrue(all(any(p[-255:]) for p in wave_planes(self.wav)))
        self.assertEqual(len(full), 4 * ace.N * 8)
        edited = clip(full, 1011, 1068, 2) + clip(full, 2028, 4096, 2)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = mp4(pcm_track(), replace(source, edit_version=int(fragmented)),
                                    fragmented=fragmented, fragment_size=2)
                self.movie.write_bytes(data)
                opts = "--stream", "1"
                header, frames = self.inspect(self.movie, units, offsets[1], *opts, rate=rate)
                self.assertEqual((header["stream"], header["decoder_profile"], header["fragmented"]),
                                 (1, profile, fragmented))
                self.assertEqual(header["time_base"], [1, source.clock])
                self.assertEqual([r["decode_time"] for r in frames], [i * source.ticks for i in range(len(units))])
                pcm, _ = self.render(self.movie, *opts, rate=rate, target=target)
                self.assertTrue(pcm == edited, "edited ACE PCM differs from raw PCM")
                # Reverse, straddle a splice, rewind and replay the last prediction.
                cuts = [(2124, 1), (56, 2), (0, 1), (76, 2), (56, 2), (1101, 1024)]
                requests = self.check_ranges(self.movie, pcm, cuts, *opts, rate=rate, target=target)
                self.assertGreater(requests[-1]["checkpoint_frame"], 0)

    def test_partial_and_external_binding(self):
        units = ace.surround(2, False), ace.surround(2, True)
        self.raw.write_bytes(b"".join(units))
        offsets = [0, len(units[0])]
        self.inspect(self.raw, units, offsets, binding="partial", roles=["lfe", "centre"] + [None] * 4)
        self.reject_render(self.raw, target="5.1")
        self.inspect(self.raw, units, offsets, *ORDER, binding="external", roles=SURROUND)
        pcm, report = self.render(self.raw, *ORDER, target="5.1")
        segment, = (r for r in report if r["type"] == "segment")
        planes = {s["name"]: plane for s, plane in zip(segment["speakers"], wave_planes(self.wav))}
        # The encoder puts surrounds before fronts. Each pair uses distinct IMDCT bins.
        tones = ace.expected(False, 2) + ace.expected(True, 2, 0) + ace.expected(True, 2, 1)
        for name, values in zip(SURROUND[1:], tones):
            ace.compare(planes[name], values, name)
        self.assertAlmostEqual(sum(planes["lfe"][:ace.N]) / ace.N, 4.48 / 128, delta=1e-7)
        self.check_ranges(self.raw, pcm, [(2047, 1), (1023, 2), (0, 1)], *ORDER, target="5.1")

    def test_rem_row_order_and_source_order(self):
        units = ace.rem_frames()[:2]
        self.movie.write_bytes(mp4(track(units, 0x3f), fragmented=True)[0])
        mask = "--dts-bed-order", "mask"
        self.reject_render(self.movie, *ORDER)
        self.reject_render(self.movie, *mask)
        pcm, _ = self.render(self.movie, *ORDER, *mask)
        # The matrix sends centre with opposite signs. Its coefficients
        # rise from zero across both AUs, before the global gain applies.
        q = 23170 / 32768
        centre, = ace.expected(False, 2)
        fronts = ace.expected(True, 2, 1)
        for sign, front, plane in zip((1, -1), fronts, wave_planes(self.wav)):
            expected = [q * (x + sign * q * c) * (1 - .9978 ** (n + 1))
                        for n, (x, c) in enumerate(zip(front, centre))]
            ace.compare(plane, expected, sign)
        self.check_ranges(self.movie, pcm, [(1023, 2), (0, 1), (2047, 1)], *ORDER, *mask)

    def test_single_sample_mask_conflict(self):
        # A surround pair in udts has the same channel count as the front pair.
        self.movie.write_bytes(mp4(track(pair()[:1], 0x18))[0])
        self.invoke("inspect", self.movie, reject=True)
        self.reject_render(self.movie)

    def test_profile_three_layout_limits_and_empty_track(self):
        # The same stream is declared with two LFE positions or ten
        # full-band positions, both beyond the native ACE decoder.
        good = track(pair(), 6, profile=3)
        entries = [replace(good, samples=()), track(pair(), 0x10020, profile=3),
                   track(pair(), 0x7df, profile=3), good]
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                self.movie.write_bytes(mp4(*entries, fragmented=fragmented)[0])
                *unavailable, valid = rows(subprocess.check_output([cli, "tracks", self.movie]))
                self.assertEqual([r["diagnostic"]["status"] for r in unavailable], ["unsupported"] * 3)
                self.assertTrue(valid["codec_supported"])
                header, *_ = self.invoke("inspect", self.movie)
                self.assertEqual(header["stream"], 3)
                for index in range(3):
                    self.invoke("inspect", self.movie, "--stream", str(index), reject=True)

    def test_catalogue_probes_only_the_first_sample(self):
        sync, pred = pair()
        damaged = track((sync, pred[:-1]), 6)
        partial = track((ace.surround(2, False),), 0x3f)
        self.movie.write_bytes(mp4(pcm_track(), damaged, partial)[0])
        _, stereo, surround = rows(subprocess.check_output([cli, "tracks", self.movie]))
        self.assertEqual([(r["stream"], r["channels"], r["codec_supported"], r["scene_bound"])
                          for r in (stereo, surround)], [(1, 2, True, True), (2, 6, True, False)])
        self.invoke("inspect", self.movie, "--stream", "1", reject=True)
        # With an explicit MP4 stream, the entry identifies the Profile 2 reader.
        report = rows(subprocess.check_output([cli, "inspect", self.movie, "--stream", "2"]))
        frame, = (r for r in report if r["type"] == "frame")
        self.assertEqual(frame["ace_binding"], "partial")

    def test_auto_detection_and_shared_level_options(self):
        units = ace.static_frames(gains=(0, 54))
        self.raw.write_bytes(b"".join(units))
        reference, _ = self.render(self.raw, "--dts-drc", "low")
        for profile in (None, 2, 3):
            source = self.raw
            if profile:
                self.movie.write_bytes(mp4(track(units, 6, profile=profile))[0])
                source = self.movie
            subprocess.run([cli, "render", source, "--dts-drc", "low", "--target", "2.0",
                            "-o", self.wav, "--overwrite"], check=True)
            self.assertEqual(wav_payload(self.wav), reference)
            frames = [r for r in rows(self.report.read_text()) if r["type"] == "frame"]
            self.assertEqual([r["ace_object_gain"] for r in frames], [0, 0, 23170/32768, 23170/32768, 1])

    def test_catalogue_and_renderer_file_diagnostics(self):
        first, _ = pair()
        damaged = track((first + b'X',), 6)
        partial = track((ace.surround(2, False),), 0x3f)
        data, offsets = mp4(pcm_track(), damaged, partial, fragmented=True)
        self.movie.write_bytes(data)
        _, bad, _ = rows(subprocess.check_output([cli, "tracks", self.movie]))
        self.assertFalse(bad["codec_supported"])
        self.assertEqual(bad["diagnostic"]["status"], "invalid_data")
        self.assertEqual(bad["diagnostic"]["byte"], offsets[1][0] + len(first))
        result = self.invoke("render", self.movie, "--stream", "2", target="5.1", reject=True)
        error = json.loads(result.splitlines()[0])
        self.assertEqual((error["status"], error["au"], error["byte"]), (-5, 0, offsets[2][0]))

    def test_track_mask_resolves_ambiguous_header(self):
        # Identical AU bytes admit two metadata parses. Only the second
        # track's udts identifies the signal as a front centre channel.
        unit, planes, candidates = next(ace.ambiguous_layouts())
        self.raw.write_bytes(unit)
        self.invoke("inspect", self.raw, reject=True)
        for profile in (2, 3):
            data, offsets = mp4(*(track((unit,), mask, profile=profile) for mask, *_ in candidates))
            self.movie.write_bytes(data)
            for stream, role in enumerate(("top_rear_centre", "centre")):
                self.inspect(self.movie, (unit,), offsets[stream], "--stream", str(stream), roles=[role])
            pcm, _ = self.render(self.movie, "--stream", "1", target="5.1")
            ace.compare(wave_planes(self.wav)[2], planes[0], "centre")
            self.check_ranges(self.movie, pcm, [(0, ace.N)], "--stream", "1", target="5.1")

    def test_truncated_last_prediction(self):
        sync, pred = pair()
        units = sync, pred, sync, pred[:-1]
        self.raw.write_bytes(b"".join(units))
        for profile, fragmented in ((None, False), (2, False), (2, True), (3, False), (3, True)):
            with self.subTest(profile=profile, fragmented=fragmented):
                path = self.raw
                byte = sum(map(len, units[:-1]))
                if profile:
                    data, offsets = mp4(track(units, 6, profile=profile), fragmented=fragmented, fragment_size=2)
                    self.movie.write_bytes(data)
                    path, byte = self.movie, offsets[0][-1]
                    entry, = rows(subprocess.check_output([cli, "tracks", path]))
                    self.assertTrue(entry["codec_supported"])
                error = self.invoke("inspect", path, reject=True)
                diagnostic = json.loads(error.splitlines()[0])
                self.assertEqual((diagnostic["byte"], diagnostic["au"], diagnostic["sample"]), (byte, 3, 3 * ace.N))
                self.reject_render(path)


if __name__ == "__main__":
    cli = sys.argv[1]
    unittest.main(argv=[sys.argv[0]])
