# SPDX-License-Identifier: Apache-2.0
"""DTS-UHD MP4 selection, physical AU coordinates and PCM on the edited timeline."""
from dataclasses import replace
import json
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
        channels = 2 if target == "binaural" else 8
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

    def test_only_candidate_and_implicit_sync(self):
        t = track(self.double)
        for mode in (dict(co64=True), dict(fragmented=True, fragment_size=1)):
            with self.subTest(mode=mode):
                data, offsets = mp4(pcm_track(), t, sync=False, **mode)
                self.source.write_bytes(data)
                self.check_frames(t, offsets, 1)

    def test_profile_two_reports_signalling_without_claiming_object_decode(self):
        # A Profile 2 stereo sample entry. Payload decoding is out of scope.
        entry = replace(track(self.smooth), udts=bytes.fromhex("0100000000068000"))
        data, _ = mp4(entry)
        self.source.write_bytes(data.replace(b"dtsy", b"dtsx", 1))
        row, = self.invoke("tracks", self.source)
        self.assertEqual((row["decoder_profile"], row["sample_rate"], row["waveforms"]), (2, 48000, 2))
        self.assertFalse(row["codec_supported"])
        self.assertEqual(row["diagnostic"]["status"], "unsupported")
        self.invoke("inspect", self.source, reject=True)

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

    def test_fractional_disjoint_edits(self):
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
        self.reject(mp4(replace(t, edits=((3, 107), (117, 241))))[0])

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
