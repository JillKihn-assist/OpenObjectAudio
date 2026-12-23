# SPDX-License-Identifier: Apache-2.0
"""End-to-end tests for the elementary AC-3/E-AC-3 front end."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import wave_with_fact
from python_wrapper_tests import wav_planes

HERE = Path(__file__).resolve().parent
ROOM = HERE / "c_api_room.ec3"


class Streams(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)

    def convert(self, source, *options, output="out.wav", success=True):
        path = self.work / output
        call = subprocess.run([tool, *options, source, "-o", path], capture_output=True)
        self.assertEqual(call.returncode == 0, success, call.stderr.decode())
        return path

    def test_wave_excludes_headers_and_trailing_chunks(self):
        ac3 = struct.pack("<HHIIHHH", 0x2000, 1, 48000, 4000, 3840, 16, 0)
        ec3 = struct.pack("<HHIIHHHHI", 0xfffe, 5, 48000, 13500, 2, 16, 22, 16, 0)
        ec3 += bytes.fromhex("af87fba7022dfb42a4d405cd93843bdd")
        for fmt, frame, channels in [(ac3, HERE / "c_api_mono.ac3", 1), (ec3, ROOM, 5)]:
            with self.subTest(frame=frame):
                # Cross both the input buffer boundary and a syncframe boundary.
                payload = frame.read_bytes() * 257
                raw, wrapped = self.work / "stream", self.work / "wrapped"
                raw.write_bytes(payload)
                wrapped.write_bytes(wave_with_fact(fmt, 1536 * 257, payload, b"JUNK\x04\0\0\0test"))
                direct = self.convert(raw, "decode", "--base", "--overwrite")
                decoded = self.convert(wrapped, "decode", "--base", "--overwrite", output="wrapped.wav")
                self.assertEqual(decoded.read_bytes(), direct.read_bytes())
                self.assertEqual([len(p) for p in wav_planes(direct)], [1536 * 257] * channels)

    def test_failure_does_not_publish_partial_output(self):
        source = self.work / "truncated"
        source.write_bytes(ROOM.read_bytes() * 4 + ROOM.read_bytes()[:-1])
        out = self.work / "out.wav"
        out.write_bytes(b"original")
        self.convert(source, "decode", "--base", "--overwrite", success=False)
        self.assertEqual(out.read_bytes(), b"original")
        self.assertEqual(set(self.work.iterdir()), {out, source})

    def test_reconfiguration_keeps_the_filter_tail(self):
        if not features["joc"]:
            self.skipTest("requires JOC tables")
        many = self.work / "repeat.ec3"
        many.write_bytes(ROOM.read_bytes() * 2)
        single = wav_planes(self.convert(ROOM, "decode", "--scene"))
        twice = wav_planes(self.convert(many, "decode", "--scene", output="twice.wav"))
        self.assertEqual([len(p) for p in single], [2688, 2688])
        self.assertEqual([len(p) for p in twice], [5376, 5376])
        # The JOC boundary flushes its filters. The underlying IMDCT carries
        # the previous frame's overlap into the next segment.
        for first, combined in zip(single, twice):
            self.assertTrue(first == combined[:2688])
            self.assertTrue(any(combined[2688:]))
        if features["oamd_render"]:
            out = self.convert(many, "render", "--target", "7.1.4", output="layout.wav")
            rendered = wav_planes(out)
            self.assertEqual([len(p) for p in rendered], [5376] * 12)
            self.assertEqual([i for i, plane in enumerate(rendered) if any(plane)], [10, 11])
            # OAMD ramps the initial bed gains over the 577-sample lead-in.
            for channel, reference in zip(rendered[10:], twice):
                for start in (0, 2688):
                    self.assertTrue(channel[start + 577:start + 2688] == reference[start + 577:start + 2688])


if __name__ == "__main__":
    tool = Path(sys.argv.pop(1)).resolve()
    features = json.loads(subprocess.check_output([tool, "capabilities"]))["features"]
    unittest.main()
