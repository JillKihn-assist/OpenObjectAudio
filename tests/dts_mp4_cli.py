# SPDX-License-Identifier: Apache-2.0
"""DTS-UHD MP4 selection, physical AU coordinates and PCM on the edited timeline."""
from dataclasses import replace
from fractions import Fraction
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import wav_payload
from dts_mp4_fixture import SYNC, mp4, pcm_track, track


def rows(text):
    return [json.loads(line) for line in text.splitlines()]


def clip(pcm, begin, end, channels=8):
    stride = channels * 4  # Interleaved float32, 5.1.2 by default.
    return pcm[begin * stride:end * stride]


def multipart_track(path, **options):
    # Table B-4. Two metadata chunks and XLL share a single sample.
    # MaxPayloadCode 5 reserves 65536 bytes for this one-presentation track.
    t = track(path, **options)
    return replace(t, udts=t.udts[:1] + b"\xa0" + t.udts[2:])


class DtsMp4Tests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        subprocess.run([fixture, self.work], check=True)
        self.source = self.work / "input.mp4"
        self.wav = self.work / "out.wav"
        self.report = self.work / "out.wav.jsonl"
        self.smooth = self.work / "smooth.dtsuhd"
        self.double = self.work / "double-rate.dtsuhd"

    def invoke(self, *args, reject=False):
        result = subprocess.run([cli, *args], capture_output=True, text=True)
        if reject:
            self.assertEqual(result.returncode, 1, (args, result.stderr))
            return result.stderr
        self.assertEqual(result.returncode, 0, result.stderr)
        return rows(result.stdout)

    def render(self, src, *options, target="5.1.2", rate=48000):
        self.invoke("render", src, "--target", target, "--overwrite", "-o", self.wav, *options)
        report = rows(self.report.read_text(encoding="utf-8"))
        segment, = (r for r in report if r["type"] == "segment")
        channels = 2 if target in ("2.0", "binaural") else 8
        self.assertEqual((segment["rate"], segment["channels"]), (rate, channels))
        pcm = wav_payload(self.wav)
        self.assertTrue(pcm)
        self.assertEqual(len(pcm), report[-1]["exported_samples"] * channels * 4)
        return pcm

    def check_frames(self, t, offsets, index, *options):
        header, *rest = self.invoke("inspect", self.source, *options)
        self.assertEqual((header["stream"], header["codec"], header["sample_rate"], header["time_base"]),
                         (index, "dts_uhd", t.rate, [1, t.clock]))
        frames = [r for r in rest if r["type"] == "frame"]
        count = t.ticks * t.rate // t.clock
        self.assertEqual([(r["source_byte"], r["access_unit_bytes"]) for r in frames],
                         list(zip(offsets[index], map(len, t.samples))))
        self.assertEqual([(r["start_sample"], r["sample_count"]) for r in frames],
                         [(n * count, count) for n in range(len(t.samples))])
        self.assertEqual([(r["decode_time"], r["sync"]) for r in frames],
                         [(n * t.ticks, s.startswith(SYNC)) for n, s in enumerate(t.samples)])
        for r in frames:
            self.assertTrue(r["scene_bound"])
            self.assertEqual({e["id"]: e["signals"] for e in r["elements"]}, {1793: [770], 2817: [769]})

    def test_interleaved_tracks(self):
        streams = pcm_track(), track(self.smooth), track(self.double)
        reference = self.render(self.smooth), self.render(self.double, rate=96000)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = mp4(*streams, fragmented=fragmented)
                self.source.write_bytes(data)
                tracks = self.invoke("tracks", self.source)
                self.assertEqual([t["stream"] for t in tracks], [0, 1, 2])
                self.assertEqual((tracks[0]["codec"], tracks[0]["sample_rate"], tracks[0]["channels"]),
                                 ("pcm_s16le", 48000, 2))
                for i, t in enumerate(streams[1:], 1):
                    row = tracks[i]
                    self.assertEqual((row["codec"], row["sample_rate"], row["fragmented"], row["samples"]),
                                     ("dts_uhd", t.rate, fragmented, len(t.samples)))
                    self.assertEqual((row["decoder_profile"], row["waveforms"], row["time_base"]),
                                     (3, 2, [1, t.clock]))
                    opts = "--stream", str(i)
                    self.check_frames(t, offsets, i, *opts)
                    self.assertEqual(self.render(self.source, *opts, rate=t.rate), reference[i-1])
                # Two valid candidates require explicit selection. Stream 0
                # exists, but is PCM, and stream 3 does not exist.
                for args in ((), ("--dts-uhd", "--stream", "0"), ("--stream", "3")):
                    self.invoke("inspect", self.source, *args, reject=True)

    def test_multiple_presentations_in_one_track(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_presentation_selection"]:
            self.skipTest("requires presentation selection")
        raw = self.work / "presentations.dtsuhd"
        t = track(raw, presentations=3, repeat=2)
        option = "--dts-uhd-presentation"
        default = self.render(raw) * 2
        alternate = self.render(raw, option, "1") * 2
        self.assertNotEqual(default, alternate)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                choices = [{"presentation": 0, "index": 1}, {"presentation": 1, "index": 2}]
                entry = t
                if fragmented:
                    # IDTagPresent bits address AP0 and AP2 in wire order.
                    # Only the latter appears among the selectable presentations.
                    tag = bytes(range(16))
                    entry = replace(t, udts=t.udts[:-1] + b"\x28" + bytes(16) + tag)
                    choices[1]["id_tag"] = tag.hex()
                data, offsets = mp4(pcm_track(), entry, fragmented=fragmented, fragment_size=4)
                self.source.write_bytes(data)
                _, row = self.invoke("tracks", self.source)
                self.assertTrue(row["codec_supported"])
                self.assertEqual((row["presentations"], row["waveforms"], row["uhd_waveform_count"]), (3, 2, 2))
                self.assertEqual((row["uhd_presentation_count"], row["uhd_selectable_mask"],
                                  row["uhd_presentation_index"], row["uhd_presentation_mask"]), (3, 6, 1, 3))
                self.assertEqual(row["dts_uhd_presentations"], choices)
                self.assertEqual(self.render(self.source), default)
                args = ("--stream", "1", option, "1")
                self.assertEqual(self.render(self.source, *args), alternate)
                header, *rest = self.invoke("inspect", self.source, *args)
                self.assertEqual((header["stream"], header["dts_uhd_presentation"]), (1, 1))
                frames = [r for r in rest if r["type"] == "frame"]
                self.assertEqual([f["source_byte"] for f in frames], offsets[1])
                self.assertEqual([(f["uhd_presentation_index"], f["signal_ids"]) for f in frames],
                                 [(2, [770])] * len(t.samples))
                self.invoke("inspect", self.source, option, "2", reject=True)

    def test_uhd_playback_selects_measurement_from_requested_presentation(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_playback"]:
            self.skipTest("requires DTS-UHD playback levels")
        path = self.work / "playback-aps.dtsuhd"
        options = ("--dts-uhd-presentation", "1", "--dts-adjust", "7,-6", "--dts-target-loudness", "0")
        reference = self.render(path, *options)
        # AP 1 has a constant -18 dB measurement. Its dependency AP 0
        # changes level midstream, but shares the programme's +18 dB gain.
        self.assertEqual(len(reference), 8192 * 8 * 4)
        for i, frame in enumerate(struct.iter_unpack("<8f", reference)):
            sample = (-1 if i % 2 else 1) * (1000 + i) / 32768
            self.assertAlmostEqual(frame[0], sample * 10 ** (18 / 20), delta=1e-6)
            self.assertAlmostEqual(frame[2], sample * 10 ** (12 / 20), delta=1e-6)
        audio = track(path, waveforms=1, presentations=2)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, _ = mp4(pcm_track(), audio, fragmented=fragmented, fragment_size=4)
                self.source.write_bytes(data)
                self.assertEqual(self.render(self.source, "--stream", "1", *options), reference)
                report = rows(self.report.read_text(encoding="utf-8"))
                levels = [r["dts_playback"] for r in report if r["type"] == "frame"]
                self.assertEqual([(p["presentation_index"], p["measured_loudness"], p["normalization_db"])
                                  for p in levels], [(1, -18, 18)] * 8)

    def test_uhd_bed_sample_entry_and_active_layout(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_bed_mask_order"]:
            # With no default mask field a manually selected point cannot
            # validate a type 0 declaration on an older reader.
            self.source.write_bytes(mp4(track(self.smooth, representation=0, channel_mask=6))[0])
            self.invoke("inspect", self.source, "--dts-object", "7", reject=True)
            return
        cases = (("bed-10", 1, 0, 1), ("bed-rem", 6, 0, 0x3f), ("bed-mixed", 6, 7, 0), ("hoa-rem", 2, 4, 0))
        streams, reference = [], []
        order = ("--dts-bed-order", "mask")
        for name, count, representation, mask in cases:
            path = self.work / f"{name}.dtsuhd"
            streams.append(track(path, waveforms=count, representation=representation, channel_mask=mask, repeat=2))
            reference.append(self.render(path, *order) * 2)
        for fragmented in (False, True):
            data, offsets = mp4(*streams, fragmented=fragmented, fragment_size=3)
            self.source.write_bytes(data)
            directory = self.invoke("tracks", self.source)
            for i, (name, count, representation, mask) in enumerate(cases):
                with self.subTest(name=name, fragmented=fragmented):
                    row = directory[i]
                    self.assertEqual((row["waveforms"], row["uhd_representation"], row.get("uhd_channel_mask", 0)),
                                     (count, representation, mask))
                    # Catalogue probing uses strict order. A multi-channel
                    # bed becomes readable after the caller supplies the order.
                    self.assertEqual(row["codec_supported"], count != 6)
                    args = ("--stream", str(i), "--dts-uhd-presentation", "0", *order)
                    frames = [r for r in self.invoke("inspect", self.source, *args) if r["type"] == "frame"]
                    self.assertEqual([f["source_byte"] for f in frames], offsets[i])
                    self.assertEqual([f["uhd_default_representation"] for f in frames], [representation] * 6)
                    self.assertEqual(self.render(self.source, *args), reference[i])

        # Same speaker count, side pair in place of surrounds. Derived
        # gain-adjusted planes must also stay out of channelcount.
        bed = self.work / "bed.dtsuhd"
        for bad in (track(bed, waveforms=6, representation=0, channel_mask=0x627),
                    replace(streams[1], waveforms=12), track(bed, waveforms=6, representation=6),
                    track(self.work / "bed-mixed.dtsuhd", waveforms=6, representation=0, channel_mask=0x3f)):
            self.source.write_bytes(mp4(bad)[0])
            self.invoke("inspect", self.source, *order, reject=True)

    def test_uhd_mix_gains_advance_during_omitted_samples(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_rem_smoothing"]:
            self.skipTest("requires DTS-UHD rendering exception smoothing")
        # Omit the matrix reversal and resume midway through the decay
        # of the missing routes. The next window includes the switch to λ=0.
        edits = ((128, 128), (1728, 192), (2047, 257))
        cases = [("bed-smooth", 6, 0, 0x3f), ("hoa-smooth", 2, 4, 0)]
        if caps["dts_uhd_point_rem"]:
            cases.extend((("point-rem", 2, 6, 0), ("multipoint-rem-smooth", 1, 6, 0)))
        streams = [track(self.work / f"{name}.dtsuhd", waveforms=count, representation=kind,
                         channel_mask=mask, edits=edits) for name, count, kind, mask in cases]
        self.source.write_bytes(mp4(*streams, movie_clock=48000)[0])
        for i, (name, _, kind, _) in enumerate(cases):
            with self.subTest(stream=name):
                raw = self.work / f"{name}.dtsuhd"
                args = ("--dts-bed-order", "mask") if kind == 0 else ()
                full = self.render(raw, *args, target="2.0")
                expected = b"".join(clip(full, start, start + length, 2) for start, length in edits)
                self.assertEqual(self.render(self.source, "--stream", str(i), *args, target="2.0"), expected)

    def test_ambix_tracks_count_encoded_waveforms(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_hoa"]:
            # Older readers can decode the points but cannot validate a
            # mixed-presentation declaration against the decoded frame.
            self.reject(mp4(track(self.smooth, representation=7))[0])
            return
        cases = (("hoa-matrix", 2, 4, 4), ("hoa-order2", 9, 9, 4), ("hoa-mixed", 4, 4, 7))
        streams, reference = [], []
        for name, encoded, _, representation in cases:
            path = self.work / f"{name}.dtsuhd"
            streams.append(track(path, waveforms=encoded, representation=representation, repeat=2))
            reference.append(self.render(path) * 2)
        for fragmented in (False, True):
            data, offsets = mp4(pcm_track(), *streams, fragmented=fragmented, fragment_size=3)
            self.source.write_bytes(data)
            directory = self.invoke("tracks", self.source)
            for i, (name, encoded, acns, representation) in enumerate(cases, 1):
                with self.subTest(stream=name, fragmented=fragmented):
                    track_info = directory[i]
                    self.assertTrue(track_info["codec_supported"])
                    self.assertEqual((track_info["uhd_representation"], track_info["uhd_default_representation"]),
                                     (representation, representation))
                    self.assertEqual((track_info["waveforms"], track_info["uhd_waveform_count"]), (encoded, encoded))
                    options = ("--stream", str(i))
                    frames = [r for r in self.invoke("inspect", self.source, *options) if r["type"] == "frame"]
                    self.assertEqual([r["source_byte"] for r in frames], offsets[i])
                    self.assertEqual([len(r["signal_ids"]) for r in frames], [encoded + acns] * 6)
                    self.assertEqual(self.render(self.source, *options), reference[i - 1])

        # A scene's six planes include four derived ACNs. Declaring six
        # XLL waveforms is invalid even though the scene has that width.
        self.reject(mp4(replace(streams[0], waveforms=6))[0])
        self.reject(mp4(track(self.work / "hoa-matrix.dtsuhd", representation=6))[0])
        self.reject(mp4(track(self.work / "hoa-mixed.dtsuhd", waveforms=4, representation=4))[0])
        self.reject(mp4(track(self.smooth, representation=4))[0])

    def test_point_initialization_is_specific_to_the_selected_track(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_new_points"]:
            self.skipTest("requires type 7 point initialization")
        modes = ("object-defaults", "point-start")
        sources = []
        for name in ("defaults", "start"):
            raw = self.work / f"twice-{name}.dtsuhd"
            raw.write_bytes((self.work / f"new-points-{name}.dtsuhd").read_bytes() * 2)
            sources.append(raw)
        reference = [self.render(path, "--dts-new-points", mode) for path, mode in zip(sources, modes)]
        self.assertNotEqual(reference[0], reference[1])
        for fragmented in (False, True):
            data, offsets = mp4(pcm_track(), *map(track, sources), fragmented=fragmented, fragment_size=4)
            self.source.write_bytes(data)
            directory = self.invoke("tracks", self.source)
            for i, (mode, other, expected) in enumerate(zip(modes, reversed(modes), reference), 1):
                with self.subTest(fragmented=fragmented, mode=mode):
                    # Strict probing has no instruction for the new indices.
                    self.assertFalse(directory[i]["codec_supported"])
                    self.assertEqual(directory[i]["diagnostic"],
                                     {"byte": offsets[i][0], "message": "unsupported_dts_uhd_source_count_change"})
                    args = ("--stream", str(i), "--dts-uhd-presentation", "0", "--dts-new-points")
                    header, *rest = self.invoke("inspect", self.source, *args, mode)
                    self.assertEqual((header["stream"], header["dts_new_points"]), (i, mode))
                    frames = [f for f in rest if f["type"] == "frame"]
                    self.assertEqual([f["source_byte"] for f in frames], offsets[i])
                    self.assertEqual([len(f["elements"]) for f in frames], [5, 7, 7, 7] * 2)
                    self.assertEqual(self.render(self.source, *args, mode), expected)
                    # The opposite interpretation gives duplicate or out-of-range
                    # indices in these two streams. An override must stay fixed.
                    err = self.invoke("inspect", self.source, *args, other, reject=True)
                    diagnostic = json.loads(err.splitlines()[0])
                    self.assertEqual((diagnostic["message"], diagnostic["byte"]),
                                     ("invalid_dts_uhd_source_index", offsets[i][0]))

    def test_multiple_metadata_chunks_share_one_mp4_sample(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_presentation_selection"]:
            self.skipTest("requires the UHD presentation directory")
        raw = self.work / "parts.dtsuhd"
        t = multipart_track(raw, repeat=2)
        reference = self.render(self.work / "parts-reference.dtsuhd") * 2
        # A 32 KiB limit would allow each metadata chunk separately but
        # cannot hold the complete sync AU.
        self.reject(mp4(replace(t, udts=t.udts[:1] + b"\x80" + t.udts[2:]))[0])
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = mp4(pcm_track(), t, fragmented=fragmented, fragment_size=4)
                self.source.write_bytes(data)
                _, row = self.invoke("tracks", self.source)
                self.assertTrue(row["codec_supported"])
                self.assertEqual((row["samples"], row["uhd_presentation_count"]), (8, 1))
                frames = [f for f in self.invoke("inspect", self.source) if f["type"] == "frame"]
                self.assertEqual([(f["source_byte"], f["access_unit_bytes"], f["start_sample"]) for f in frames],
                                 [(offsets[1][i], len(s), 512 * i) for i, s in enumerate(t.samples)])
                self.assertEqual(self.render(self.source), reference)
                # The second metadata CRC precedes the XLL sync. Object 41
                # only appears in predictive frames, so this AU has no match.
                data[offsets[1][4] + t.samples[4].index(bytes.fromhex("41a29547")) - 1] ^= 1
                self.source.write_bytes(data)
                err = self.invoke("inspect", self.source, "--dts-object", "41", reject=True)
                diagnostic = json.loads(err.splitlines()[0])
                self.assertEqual((diagnostic["message"], diagnostic["au"], diagnostic["byte"], diagnostic["sample"]),
                                 ("dts_uhd_metadata_crc", 4, offsets[1][4], 2048))

    def test_track_choices_survive_default_scale_rejection(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_presentation_selection"]:
            self.skipTest("requires presentation selection")
        raw = self.work / "presentation-scales.dtsuhd"
        t = track(raw, presentations=3)
        tag = bytes(range(16))
        tagged = replace(t, udts=t.udts[:-1] + b"\x08" + tag)
        # The default mix needs an explicit scale. Only a matching
        # sample entry can supply tags for the selectable APs.
        data, offsets = mp4(track(raw, presentations=2), tagged)
        self.source.write_bytes(data)
        mismatch, row = self.invoke("tracks", self.source)
        self.assertNotIn("dts_uhd_presentations", mismatch)
        self.assertFalse(row["codec_supported"])
        self.assertEqual(row["diagnostic"], {"byte": offsets[1][0], "message": "unsupported_dts_uhd_presentation_scale"})
        self.assertEqual((row["probe"], row["uhd_presentation_count"], row["uhd_selectable_mask"]),
                         ("first_access_unit_directory", 3, 6))
        self.assertEqual(row["dts_uhd_presentations"],
                         [{"presentation": 0, "index": 1}, {"presentation": 1, "index": 2, "id_tag": tag.hex()}])
        for key in ("uhd_presentation_index", "uhd_presentation_mask", "uhd_waveform_count"):
            self.assertNotIn(key, row)
        option = "--dts-uhd-presentation", str(row["dts_uhd_presentations"][1]["presentation"])
        expected = self.render(raw, *option, "--dts-scale", "table-25")
        self.assertEqual(self.render(self.source, "--stream", "1", *option, "--dts-scale", "table-25"), expected)

    def test_track_counts_include_dependencies_and_unselected_waveforms(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_presentation_selection"]:
            self.skipTest("requires presentation selection")
        path = self.work / "presentations.dtsuhd"
        good = track(path, presentations=3)
        # udts counts all APs, including AP0. AudioSampleEntry counts
        # both waveforms, even though AP2 only sends one to the renderer.
        for bad in (track(path, presentations=2), replace(good, waveforms=1)):
            data, _ = mp4(bad, good, fragmented=True)
            self.source.write_bytes(data)
            tracks = self.invoke("tracks", self.source)
            self.assertEqual([(r["stream"], r["codec_supported"]) for r in tracks], [(0, False), (1, True)])
            self.invoke("inspect", self.source, "--stream", "0", "--dts-uhd-presentation", "1", reject=True)
        # A later sync changes the total to one. Ordinal zero is still
        # valid in the elementary stream, but the MP4 declaration is stale.
        changed = self.work / "changed.dtsuhd"
        changed.write_bytes(path.read_bytes() + self.smooth.read_bytes())
        frames = self.invoke("inspect", changed, "--dts-uhd-presentation", "0")
        self.assertEqual([r["uhd_presentation_index"] for r in frames if r["type"] == "frame"],
                         [1, 1, 1, 1, 0, 0])
        err = self.invoke("inspect", changed, "--dts-uhd-presentation", "1", reject=True)
        diag = json.loads(err.splitlines()[0])
        self.assertEqual((diag["status"], diag["au"], diag["sample"], diag["byte"]),
                         (-4, 4, 2048, path.stat().st_size))
        self.source.write_bytes(mp4(track(changed, presentations=3), fragmented=True, fragment_size=4)[0])
        row, = self.invoke("tracks", self.source)
        self.assertTrue(row["codec_supported"])
        self.invoke("inspect", self.source, "--dts-uhd-presentation", "0", "-o", self.report, reject=True)
        self.assertFalse(self.report.exists())

    def test_44100_base_clock(self):
        for rate in (44100, 88200):
            raw = self.work / f"objects-{rate}.dtsuhd"
            t = track(raw)
            reference = self.render(raw, rate=rate)
            for fragmented in (False, True):
                with self.subTest(rate=rate, fragmented=fragmented):
                    data, offsets = mp4(t, fragmented=fragmented, fragment_size=1)
                    self.source.write_bytes(data)
                    self.check_frames(t, offsets, 0)
                    self.assertEqual(self.render(self.source, rate=rate), reference)

    def test_pbr_probe_and_physical_packets(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_pbr"]:
            self.skipTest("requires DTS-UHD PBR")
        for name in ("objects-pbr", "objects-192000-pbr"):
            raw = self.work / (name + ".dtsuhd")
            audio = track(raw)
            full = self.render(raw, rate=audio.rate)
            elementary = [r for r in self.invoke("inspect", raw) if r["type"] == "frame"]
            for fragmented in (False, True):
                with self.subTest(name=name, fragmented=fragmented):
                    data, offsets = mp4(pcm_track(), audio, fragmented=fragmented, fragment_size=2)
                    self.source.write_bytes(data)
                    row = self.invoke("tracks", self.source)[1]
                    self.assertEqual((row["codec_supported"], row["probe"], row["uhd_waveform_count"]),
                                     (True, "first_lossless_access_unit", 2))
                    opts = ("--stream", "1")
                    frames = [r for r in self.invoke("inspect", self.source, *opts) if r["type"] == "frame"]
                    self.assertEqual([r["source_byte"] for r in frames], offsets[1])
                    self.assertEqual([r["access_unit_bytes"] for r in frames], list(map(len, audio.samples)))
                    self.assertEqual([r["decode_time"] for r in frames], [i * audio.ticks for i in range(8)])
                    self.assertEqual([r["uhd_pbr"] for r in frames], [r["uhd_pbr"] for r in elementary])
                    self.assertEqual(self.render(self.source, *opts, rate=audio.rate), full)

    def test_pbr_probe_defers_only_waveform_validation(self):
        caps, = self.invoke("capabilities")
        if not caps["dts_uhd_pbr"]:
            self.skipTest("requires DTS-UHD PBR")
        t = track(self.work / "objects-pbr.dtsuhd")
        longer = replace(t, ticks=1024, udts=b"\x05" + t.udts[1:])
        for fragmented in (False, True):
            # The first physical packet supplies the clock. Waveform count
            # becomes observable only when AU 3 finishes the first XLL frame.
            for broken, packet in ((longer, 0), (replace(t, waveforms=1), 3)):
                with self.subTest(fragmented=fragmented, packet=packet):
                    data, offsets = mp4(broken, fragmented=fragmented, fragment_size=2)
                    self.source.write_bytes(data)
                    row, = self.invoke("tracks", self.source)
                    self.assertFalse(row["codec_supported"])
                    self.assertEqual(row["diagnostic"]["byte"], offsets[0][packet])
                    self.invoke("inspect", self.source, reject=True)
            short = replace(t, samples=t.samples[:3])
            data, offsets = mp4(short, fragmented=fragmented, fragment_size=2)
            self.source.write_bytes(data)
            row, = self.invoke("tracks", self.source)
            self.assertFalse(row["codec_supported"])
            end = offsets[0][-1] + len(short.samples[-1])
            self.assertEqual(row["diagnostic"], dict(byte=end, message="truncated_dts_uhd_initial_delay"))
            error = json.loads(self.invoke("inspect", self.source, reject=True).splitlines()[0])
            self.assertEqual((error["byte"], error["au"], error["sample"]), (end, 3, 1536))
            self.invoke("render", self.source, "--target", "5.1", "-o", self.wav, reject=True)
            self.assertFalse(self.wav.exists() or self.report.exists())

    def test_fourfold_rate_samples_and_fractional_edits(self):
        for rate in (176400, 192000):
            raw = self.work / f"objects-{rate}.dtsuhd"
            full = self.render(raw, rate=rate)
            # Three media ticks per base-clock tick. Express edit durations
            # in the movie's 90 kHz clock and round only the final endpoints.
            audio = track(raw, clock=3 * (rate // 4))
            edits = ((11, 193), (1487, 143), (2543, 137))
            cuts = []
            for start, length in edits:
                first = Fraction(start * rate, audio.clock)
                end = first + Fraction(length * rate, 90000)
                cuts.append(clip(full, math.ceil(first), math.ceil(end)))
            for fragmented in (False, True):
                with self.subTest(rate=rate, fragmented=fragmented):
                    edited = replace(audio, edits=edits, edit_version=int(fragmented))
                    data, offsets = mp4(pcm_track(), edited, fragmented=fragmented)
                    self.source.write_bytes(data)
                    row = self.invoke("tracks", self.source)[1]
                    self.assertEqual((row["decoder_profile"], row["sample_rate"], row["codec_supported"]),
                                     (3, rate, True))
                    self.check_frames(edited, offsets, 1, "--stream", "1")
                    self.assertEqual(self.render(self.source, "--stream", "1", rate=rate), b"".join(cuts))

    def test_fourfold_rate_multiplier_conflicts(self):
        audio = track(self.work / "objects-192000.dtsuhd")
        schedule = self.work / "ranges.txt"
        schedule.write_text("0 1\n", encoding="ascii")
        for shift in (1, 3):
            udts = bytearray(audio.udts)
            udts[6] = (udts[6] & ~0x60) | (shift << 5)
            for fragmented in (False, True):
                with self.subTest(shift=shift, fragmented=fragmented):
                    data, offsets = mp4(replace(audio, udts=bytes(udts)), fragmented=fragmented)
                    self.source.write_bytes(data)
                    row, = self.invoke("tracks", self.source)
                    self.assertFalse(row["codec_supported"])
                    self.assertEqual(row["sample_rate"], 48000 << shift)
                    if shift == 1:
                        self.assertEqual(row["diagnostic"]["byte"], offsets[0][0])
                    else:
                        self.assertEqual(row["diagnostic"]["status"], "unsupported")
                    self.invoke("inspect", self.source, reject=True)
                    for options in ((), ("--ranges", schedule)):
                        self.invoke("render", self.source, "--target", "5.1", "-o", self.wav, *options, reject=True)
                        self.assertFalse(self.wav.exists() or self.report.exists())

    def test_only_candidate_and_implicit_sync(self):
        t = track(self.double)
        for mode in (dict(co64=True), dict(fragmented=True, fragment_size=1)):
            with self.subTest(mode=mode):
                data, offsets = mp4(pcm_track(), t, sync=False, **mode)
                self.source.write_bytes(data)
                self.check_frames(t, offsets, 1)

    def test_profile_two_signalling_rejects_inconsistent_samples(self):
        # The Profile 2 sample entry declares 1024 ticks, the actual
        # Profile 3 track has 512-tick samples.
        entry = replace(track(self.smooth), udts=bytes.fromhex("0100000000068000"))
        data, _ = mp4(entry)
        self.source.write_bytes(data.replace(b"dtsy", b"dtsx", 1))
        row, = self.invoke("tracks", self.source)
        self.assertEqual((row["decoder_profile"], row["sample_rate"], row["waveforms"]), (2, 48000, 2))
        self.assertFalse(row["codec_supported"])
        self.assertEqual(row["diagnostic"]["status"], "invalid_data")
        self.assertEqual(row["diagnostic"]["message"], "DTS-UHD sample duration disagrees with udts")
        self.invoke("inspect", self.source, reject=True)

    def test_common_options_preserve_mixed_profile_selection(self):
        caps, = self.invoke("capabilities")
        if not caps.get("dts_native_ace_channel_mask"):
            self.skipTest("requires Profile 2 file support")
        from dts_ace_mp4 import pair, track as ace_track
        self.source.write_bytes(mp4(ace_track(pair(), 6), track(self.smooth))[0])
        # Shared playback options alone must never silently pick the XLL track.
        self.invoke("render", self.source, "--target", "2.0", "--dts-drc", "low", "-o", self.wav, reject=True)
        self.assertFalse(self.wav.exists())
        ace = self.render(self.source, "--stream", "0", "--dts-drc", "low", target="2.0")
        self.assertEqual(ace, self.render(self.source, "--dts-native-ace", "--dts-drc", "low", target="2.0"))
        self.assertEqual(self.render(self.source, "--dts-uhd"), self.render(self.smooth))

    def test_identical_dtsy_entries_select_by_sync_ftoc(self):
        from dts_ace_mp4 import pair
        caps, = self.invoke("capabilities")
        raw = self.work / "bed-10.dtsuhd"
        bed = track(raw, representation=0, waveforms=1, channel_mask=1)
        # Both tracks signal a single centre speaker and 1,024 samples.
        # Only the FTOC distinguishes the ACE mix from the XLL bed.
        full = replace(bed, samples=pair(False))
        raw_ace = self.work / "centre.dtsuhd"
        raw_ace.write_bytes(b"".join(full.samples))
        reference = self.render(raw)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = mp4(pcm_track(), full, bed, fragmented=fragmented)
                self.source.write_bytes(data)
                _, ace, xll = self.invoke("tracks", self.source)
                self.assertTrue(xll["codec_supported"])
                self.assertEqual(self.render(self.source, "--dts-uhd"), reference)
                for opts in ((), ("--stream", "1", "--dts-uhd"), ("--stream", "2", "--dts-native-ace")):
                    self.invoke("inspect", self.source, *opts, reject=True)
                if caps.get("dts_native_ace_channel_mask"):
                    self.assertTrue(ace["codec_supported"] and ace["scene_bound"])
                    self.assertEqual((ace["stream"], ace["decoder_profile"], ace["decoder"]), (1, 3, "native_ace_v1"))
                    pcm = self.render(self.source, "--stream", "1")
                    self.assertEqual(pcm, self.render(raw_ace))
                    self.assertEqual(self.render(self.source, "--dts-native-ace"), pcm)
                else:
                    self.assertFalse(ace["codec_supported"])
                    self.assertEqual(ace["diagnostic"]["status"], "unsupported")
                    self.invoke("inspect", self.source, "--stream", "1", reject=True)
                data[offsets[1][0] + 4] ^= 2  # Bad CRC on the mix flag.
                self.source.write_bytes(data)
                _, bad, good = self.invoke("tracks", self.source)
                self.assertFalse(bad["codec_supported"])
                self.assertEqual(bad["diagnostic"]["byte"], offsets[1][0])
                self.assertTrue(good["codec_supported"])
                self.assertEqual(self.render(self.source), reference)

    def test_catalogue_probes_first_payload(self):
        data, offsets = mp4(track(self.smooth))
        self.source.write_bytes(data)
        row, = self.invoke("tracks", self.source)
        self.assertTrue(row["codec_supported"] and row["default"])
        data[offsets[0][0] + 13] ^= 1
        self.source.write_bytes(data)
        row, = self.invoke("tracks", self.source)
        self.assertFalse(row["codec_supported"])
        self.assertEqual(row["diagnostic"]["byte"], offsets[0][0])

    def test_invalid_sibling_keeps_stream_indices(self):
        valid = track(self.double)
        broken = replace(track(self.smooth), ticks=511)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = mp4(broken, valid, fragmented=fragmented)
                self.source.write_bytes(data)
                tracks = self.invoke("tracks", self.source)
                self.assertEqual([(r["stream"], r["codec_supported"]) for r in tracks], [(0, False), (1, True)])
                self.assertEqual(tracks[0]["diagnostic"]["byte"], offsets[0][0])
                self.invoke("inspect", self.source, "--stream", "0", reject=True)
                self.check_frames(valid, offsets, 1)
                self.check_frames(valid, offsets, 1, "--stream", "1")

    def test_fragment_flags_and_smoothing_continuity(self):
        t = track(self.smooth, repeat=2, clock=96000)
        raw = self.work / "twice.dtsuhd"
        raw.write_bytes(self.smooth.read_bytes() * 2)
        reference = self.render(raw)
        self.assertNotEqual(reference[:len(reference)//2], reference[len(reference)//2:])
        for sync in (True, "first"):
            with self.subTest(sync=sync):
                data, offsets = mp4(t, fragmented=True, fragment_size=2, sync=sync)
                self.source.write_bytes(data)
                self.check_frames(t, offsets, 0, "--dts-uhd")
                self.assertEqual(self.render(self.source), reference)

    def test_edits_on_media_movie_and_pcm_clocks(self):
        # (media ticks, movie ticks) -> half-open decoded PCM range.
        # The first edit needs all smoothing history from the omitted sync AU.
        cases = ((self.smooth, 48000, (528, 840), (528, 976)),
                 (self.double, 48000, (193, 2880), (386, 3458)),
                 (self.double, 96000, (1023, 1920), (1023, 3071)))
        for src, clock, edit, (begin, end) in cases:
            t = track(src, edits=(edit,), clock=clock)
            full = self.render(src, rate=t.rate)
            for version, fragmented in ((0, False), (1, True)):
                with self.subTest(src=src.name, clock=clock, version=version):
                    data, _ = mp4(replace(t, edit_version=version), fragmented=fragmented, movie_clock=90000)
                    self.source.write_bytes(data)
                    self.assertEqual(self.render(self.source, rate=t.rate), clip(full, begin, end))

    def test_fractional_media_edits(self):
        # On a 48 kHz sample clock, [1.5, 1.5 + 856/15) selects 2..58.
        # [515.5, 515.5 + 1928/15) selects 516..644. Only the first
        # window loses one sample compared to rounding its length up.
        t = track(self.smooth, clock=96000, edits=((3, 107), (1031, 241)), edit_version=1)
        self.source.write_bytes(mp4(t)[0])
        full = self.render(self.smooth)
        self.assertEqual(self.render(self.source), clip(full, 2, 59) + clip(full, 516, 645))
        report = rows(self.report.read_text(encoding="utf-8"))
        written = [w for r in report for w in r.get("written", ())]
        self.assertEqual([(w["source_sample"], w["output_sample"], w["samples"]) for w in written],
                         [(2, 0, 57), (516, 57, 129)])
        # The media intervals overlap by less than one sample. Each
        # segment selects its own half-open range of sample instants.
        self.source.write_bytes(mp4(replace(t, edits=((3, 107), (117, 241))))[0])
        self.assertEqual(self.render(self.source), clip(full, 2, 59) + clip(full, 59, 188))

    def test_edited_binaural_tail(self):
        caps, = self.invoke("capabilities")
        if not caps["features"]["scene_binaural"]:
            self.skipTest("scene binaural renderer unavailable")
        # Last 448 frames, including the renderer's 255-frame delayed output.
        data, _ = mp4(track(self.smooth, edits=((576, 840),)))
        self.source.write_bytes(data)
        reference = self.render(self.smooth, target="binaural")
        self.assertEqual(self.render(self.source, target="binaural"), clip(reference, 576, 1024, 2))

    def reject(self, data):
        self.source.write_bytes(data)
        self.invoke("inspect", self.source, reject=True)

    def test_sample_and_configuration_conflicts(self):
        t = track(self.smooth)
        objects = track(self.work / "objects.dtsuhd")
        # Budget 8192 bytes so that the two-AU sample fits the declared
        # transport limit while violating B.3.1's one-frame requirement.
        roomy = t.udts[:1] + b"\x40" + t.udts[2:]
        cases = {
            "two AUs": replace(t, samples=(b"".join(t.samples),), udts=roomy),
            "predictive first": replace(t, samples=t.samples[::-1]),
            "sample duration": replace(t, ticks=511),
            "media clock": track(self.smooth, clock=90000),
            "PCM rate": replace(objects, udts=track(self.double).udts),
            "frame duration": replace(t, ticks=1024, udts=objects.udts),
            "payload budget": replace(t, udts=t.udts[:1] + b"\x00" + t.udts[2:]),
            "edit beyond media": replace(t, edits=((512, 1920),)),
        }
        for name, broken in cases.items():
            with self.subTest(case=name):
                self.reject(mp4(broken)[0])
        data, _ = mp4(t)
        struct.pack_into(">H", data, data.index(b"dtsy") + 20, 3)  # Two waveforms in XLL.
        self.reject(data)

    def test_sample_entry_and_data_references(self):
        data, _ = mp4(track(self.smooth))
        self.reject(data.replace(b"udts", b"free", 1))
        external = data.copy()
        struct.pack_into(">I", external, external.index(b"url ") + 4, 0)  # Not self-contained.
        self.reject(external)
        struct.pack_into(">H", data, data.index(b"dtsy") + 10, 2)  # Only one entry in dref.
        self.reject(data)

    def test_sync_declarations_and_fragment_boundaries(self):
        t = track(self.smooth)
        for fragmented in (False, True):
            with self.subTest(implicit_sync=True, fragmented=fragmented):
                self.reject(mp4(t, fragmented=fragmented, sync=False)[0])
        # Correct sample flags, but the second moof opens on a predictive AU.
        self.reject(mp4(t, fragmented=True, fragment_size=1)[0])
        data, _ = mp4(t)
        struct.pack_into(">I", data, data.index(b"stss") + 12, 2)
        self.reject(data)
        data, _ = mp4(t, fragmented=True)
        struct.pack_into(">I", data, data.index(b"trun") + 28, 0)  # Predictive AU marked sync.
        self.reject(data)
        data, _ = mp4(track(self.double), fragmented=True, fragment_size=1)
        struct.pack_into(">Q", data, data.rindex(b"tfdt") + 8, 1025)
        self.reject(data)

    def test_media_extents(self):
        t = track(self.smooth)
        for name, mode, fmt, offset in (
                (b"stco", {}, ">I", 0),
                (b"co64", dict(co64=True), ">Q", (1 << 32) + 32),
                (b"trun", dict(fragmented=True), ">i", -8)):
            with self.subTest(box=name):
                data, _ = mp4(t, **mode)
                struct.pack_into(fmt, data, data.index(name) + 12, offset)
                self.reject(data)
        # The original offsets still point to valid AUs outside any mdat.
        data, _ = mp4(t)
        self.reject(data.replace(b"mdat", b"free", 1))

    def test_each_fragment_mdat_starts_on_sync(self):
        # B.3.2 applies the extra per-mdat restriction to fragmented tracks.
        for path, fragmented in ((self.double, True), (self.smooth, False)):
            t = track(path)
            data, offsets = mp4(t, fragmented=fragmented, separate_mdats=True)
            self.source.write_bytes(data)
            self.check_frames(t, offsets, 0)
        self.reject(mp4(track(self.smooth), fragmented=True, separate_mdats=True)[0])

    def test_late_error_preserves_previous_outputs(self):
        t = track(self.smooth)
        data, offsets = mp4(pcm_track(), t, fragmented=True)
        self.source.write_bytes(data)
        self.render(self.source)
        data[offsets[1][1] + 13] ^= 1  # Predictive metadata CRC fails after one valid AU.
        self.source.write_bytes(data)
        before = {p: p.read_bytes() for p in self.work.iterdir()}
        self.invoke("render", self.source, "--target", "5.1.2", "-o", self.wav, "--overwrite", reject=True)
        err = self.invoke("inspect", self.source, "-o", self.report, "--overwrite", reject=True)
        diagnostic = json.loads(err.splitlines()[0])
        self.assertEqual((diagnostic["byte"], diagnostic["au"], diagnostic["sample"]), (offsets[1][1], 1, 512))
        self.assertEqual({p: p.read_bytes() for p in self.work.iterdir()}, before)


if __name__ == "__main__":
    cli, fixture = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
