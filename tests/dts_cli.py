# SPDX-License-Identifier: Apache-2.0
"""Raw DTS-UHD XLL object inspection, sample clocks and offline rendering."""
import argparse
import json
import math
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from cli_tests import chna_chunk, wave_planes, wave_with_fact


GAIN = 23170 / 32768  # Q15 gain code 54 on waveform 0; waveform 1 is at unity.


def source_pair(i):
    """XLL waveforms in object order, with the authored gain applied once."""
    first = (3000 + i) * (-1 if i & 1 else 1) / 32768 * GAIN
    second = (9000 + i) * (-1 if i & 2 else 1) / 32768
    return second, first


def crossing(index):
    i = index % 1024
    pair = source_pair(i)
    return pair if i < 512 else pair[::-1]


def rows(text):
    return [json.loads(line) for line in text.splitlines()]


class DtsCliTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))
        cls.features = cls.caps["features"]

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        subprocess.run([fixture, self.work], check=True)
        self.objects = self.work / "objects.dtsuhd"
        self.wav = self.work / "out.wav"
        self.sidecar = self.work / "out.wav.jsonl"

    def invoke(self, *args, code=0):
        result = subprocess.run([cli, *args], text=True, capture_output=True)
        self.assertEqual(result.returncode, code, result.stderr)
        return result

    def render(self, path, target, *options, rate=48000):
        self.invoke("render", path, "--target", target, "--overwrite", "-o", self.wav, *options)
        report = rows(self.sidecar.read_text(encoding="utf-8"))
        segment, = (r for r in report if r["type"] == "segment")
        pcm = wave_planes(self.wav)
        self.assertEqual((segment["target"], segment["rate"], segment["channels"]), (target, rate, len(pcm)))
        self.assertEqual((report[-1]["type"], report[-1]["exported_samples"]), ("end", len(pcm[0])))
        self.assertTrue(all(math.isfinite(v) for plane in pcm for v in plane))
        return report, segment, pcm

    def test_inspect_and_explicit_reader(self):
        path = self.work / "stream.bin"
        path.write_bytes(self.objects.read_bytes() * 5)  # AUs straddling the input read boundary.
        if not self.features["dts_uhd_objects"]:
            error = self.invoke("inspect", path, "--dts-uhd", code=1)
            self.assertIn("ABI 1.8" if self.caps["abi_minor"] < 8 else "DTS-UHD", error.stderr)
            self.assertFalse(error.stdout)
            return
        report = rows(self.invoke("inspect", path).stdout)
        output = self.work / "report.jsonl"
        self.invoke("inspect", path, "--dts-uhd", "--stream", "0", "-o", output)
        self.assertEqual(rows(output.read_text(encoding="utf-8")), report)
        self.assertEqual((report[0]["codec"], report[0]["time_base"]), ("dts_uhd", [1, 48000]))
        frames = [r for r in report if r["type"] == "frame"]
        self.assertEqual((len(frames), report[-1]["frames"], report[-1]["exported_samples"]), (10, 10, 0))
        size = self.objects.stat().st_size // 2
        for n, row in enumerate(frames):
            self.assertEqual((row["au"], row["source_byte"], row["access_unit_bytes"]), (n, n * size, size))
            self.assertEqual((row["start_sample"], row["sample_count"], row["sample_rate"]), (n * 1024, 1024, 48000))
            self.assertEqual((row["dts_profile"], row["profile"], row["scene_bound"]), (9, 0, True))
            # Object 7 selects waveform 1 of chunk 3, object 11 selects waveform 0.
            self.assertEqual(row["signal_ids"], [769, 770])
            self.assertEqual({e["id"]: (e["kind"], e["signals"]) for e in row["elements"]},
                             {1793: (1, [770]), 2817: (1, [769])})
            updates = {(u["element_id"], u["begin_sample"]): u for u in row["updates"]}
            self.assertEqual(len(row["updates"]), 4)
            for element, x, gain in ((1793, -0.5, 1.0), (2817, 0.5, GAIN)):
                for tick, direction in ((0, x), (512, -x)):
                    at = n * 1024 + tick
                    step = updates[element, at]
                    self.assertEqual((step["end_sample"], step["first"]), (at, step["last"]))
                    self.assertEqual(step["first"]["gain"], gain)
                    for actual, expected in zip(step["first"]["position"], (direction, math.sqrt(3) / 2, 0)):
                        self.assertAlmostEqual(actual, expected)

    def test_loudspeakers_and_predictive_frame(self):
        if not (self.features["dts_uhd_objects"] and self.features["scene_render"]):
            self.invoke("render", self.objects, "--target", "5.1", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        layouts = {"2.0": 2, "5.1": 6, "5.1.2": 8, "5.1.2-top-front": 8, "7.1.2": 10}
        if self.features["oamd_render"] or self.features["truehd_render"]:
            layouts.update({"5.1.4": 10, "7.1": 8, "7.1.4": 12, "9.1.6": 16})
        for target, channels in layouts.items():
            with self.subTest(target=target):
                report, segment, pcm = self.render(self.objects, target, "--dts-uhd")
                self.assertEqual((len(pcm), len(pcm[0])), (channels, 2048))
                self.assertEqual([s["name"] for s in segment["speakers"][:2]], ["front_left", "front_right"])
                self.assertEqual([r["render"]["delay_samples"] for r in report if r["type"] == "frame"], [0, 0])
                for c, plane in enumerate(pcm):
                    self.assertLess(max(abs(v - (crossing(i)[c] if c < 2 else 0))
                                        for i, v in enumerate(plane)), 1e-6)
        # The predictive AU reverses metadata order and moves to ±110°.
        # The height stream moves to ±90°, +30° inside its single AU.
        for target, source, role, starts in (("5.1", "movement", "surround", [0, 512]),
                                             ("5.1.2", "heights", "top_side", [0]),
                                             ("7.1.2", "heights", "top_side", [0])):
            with self.subTest(target=target, source=source):
                report, segment, pcm = self.render(self.work / (source + ".dtsuhd"), target)
                self.assertEqual([s["name"] for s in segment["speakers"][-2:]], [role + "_left", role + "_right"])
                self.assertEqual([r["start_sample"] for r in report if r["type"] == "frame"], starts)
                self.assertEqual((len(pcm), len(pcm[0])), (layouts[target], 1024))
                for i, samples in enumerate(zip(*pcm)):
                    expected = [0.0] * layouts[target]
                    offset = 0 if i < 512 else layouts[target] - 2
                    expected[offset:offset + 2] = source_pair(i)
                    self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-6)

    def test_double_rate_metadata_clock(self):
        if not self.features["dts_uhd_objects"]:
            self.skipTest("DTS-UHD decoder unavailable")
        path = self.work / "double-rate.dtsuhd"
        rows96 = rows(self.invoke("inspect", path).stdout)
        self.assertEqual(rows96[0]["time_base"], [1, 96000])
        frames = [r for r in rows96 if r["type"] == "frame"]
        self.assertEqual([(f["start_sample"], f["sample_count"]) for f in frames], [(0, 2048), (2048, 2048)])
        self.assertEqual([sorted(u["begin_sample"] for u in f["updates"]) for f in frames],
                         [[0, 0, 1024, 1024], [2048, 2048, 3072, 3072]])
        if self.features["scene_binaural"]:
            self.invoke("render", path, "--target", "binaural", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
        if self.features["scene_render"]:
            _, _, pcm = self.render(path, "5.1.2", rate=96000)
            self.assertEqual((len(pcm), len(pcm[0])), (8, 4096))
            for index, samples in enumerate(zip(*pcm)):
                i = index % 2048
                expected = [0.0] * 8
                offset = 0 if i < 1024 else 6
                expected[offset:offset + 2] = source_pair(i)
                self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-6)

    def test_binaural_delay_and_audio(self):
        if not (self.features["dts_uhd_objects"] and self.features["scene_binaural"]):
            self.invoke("render", self.objects, "--target", "binaural", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        # An independently authored ADM stereo bed feeds the same virtual
        # speakers. ADM exports the full delayed response including decay.
        reference = self.work / "reference.wav"
        fmt = struct.pack("<HHIIHH", 3, 2, 48000, 48000 * 8, 8, 32)
        chna = chna_chunk([(i, f"ATU_{i:08x}", f"AC_000100{i:02x}", "AP_00010002") for i in (1, 2)])
        data = b"".join(struct.pack("<ff", *crossing(i)) for i in range(2048))
        reference.write_bytes(wave_with_fact(fmt, 2048, data, chna))
        for name, length in (("oar-ambient", 8192), ("oar-direct", 256)):
            options = () if name == "oar-ambient" else ("--binaural-filters", name)
            report, segment, pcm = self.render(self.objects, "binaural", *options)
            self.assertEqual([s["name"] for s in segment["speakers"]], ["left_ear", "right_ear"])
            self.assertEqual((segment["delay_samples"], segment["delay_compensated"]), (255, True))
            self.assertEqual((segment["virtual_layout"], segment["binaural_filters"]), ("9.1.6", name))
            self.assertEqual((len(pcm), len(pcm[0])), (2, 2048))
            tail, = (r for r in report if r["type"] == "tail")
            self.assertEqual((tail["start_sample"], tail["samples"]), (2048, 255 + length - 1))
            self.assertEqual(tail["written"], [{"source_sample": 1793, "output_sample": 1793, "samples": 255}])
            self.assertTrue(all(any(p[-255:]) for p in pcm))
            if self.features["adm_read"]:
                _, _, delayed = self.render(reference, "binaural", *options)
                for plane, ref in zip(pcm, delayed):
                    self.assertLess(max(abs(v - e) for v, e in zip(plane, ref[255:])), 1e-6)

    def test_rejected_sources_and_rollback(self):
        if not self.features["dts_uhd_objects"]:
            self.skipTest("DTS-UHD decoder unavailable")
        # Full-channel ACE FTOC from dts_uhd_tests.cpp, with its own CRC.
        ace = self.work / "mix.bin"
        ace.write_bytes(bytes.fromhex("40411bf2 2a18032060 736e") + bytes([0xa5]) * 15)
        refused = self.invoke("inspect", ace, code=1)
        self.assertFalse(refused.stdout)
        self.assertEqual(json.loads(refused.stderr.splitlines()[0])["status"], -4)
        for src in (self.work / "fixed.dts", Path(__file__).with_name("c_api_room.ec3")):
            refused = self.invoke("inspect", src, "--dts-uhd", code=1)
            self.assertFalse(refused.stdout)
            self.assertEqual(json.loads(refused.stderr.splitlines()[0])["byte"], 0)
        self.invoke("render", self.objects, "--target", "2.0", "--native-profile", "ooa-room-v1",
                    "-o", self.wav, code=2)
        self.invoke("inspect", self.objects, "--stream", "1", code=2)
        truncated = self.work / "short.dtsuhd"
        truncated.write_bytes(self.objects.read_bytes()[:-1])
        self.wav.write_bytes(b"previous audio")
        self.sidecar.write_bytes(b"previous report")
        before = {p: p.read_bytes() for p in self.work.iterdir()}
        self.invoke("inspect", self.objects, "--overwrite", "-o", self.objects, code=1)
        error = self.invoke("inspect", truncated, "--overwrite", "-o", self.sidecar, code=1)
        d = json.loads(error.stderr.splitlines()[0])
        self.assertEqual((d["status"], d["au"], d["byte"], d["sample"]),
                         (-7, 1, self.objects.stat().st_size // 2, 1024))
        if self.features["scene_render"]:
            self.invoke("render", truncated, "--target", "5.1", "--overwrite", "-o", self.wav, code=1)
        self.assertEqual({p: p.read_bytes() for p in self.work.iterdir()}, before)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--fixture", required=True)
    args, rest = parser.parse_known_args()
    cli, fixture = args.cli, args.fixture
    unittest.main(argv=[__file__, *rest])
