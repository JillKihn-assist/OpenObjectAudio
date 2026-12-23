# SPDX-License-Identifier: Apache-2.0
"""Exercise the installed command grammar without invoking any device queries."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from truehd_render_clock import levels, stream
from fixtures.mpegh_bed import config, frames
from mpegh_bed import mhas


class CommandLine(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)

    def invoke(self, *args):
        return subprocess.check_output([tool, *args], cwd=self.work)

    def test_carrier_roundtrip(self):
        source = Path(__file__).resolve().with_name("c_api_room.ec3")
        packed = json.loads(self.invoke("pack", "eac3", source, "room audio.iec", "--chunk-frames", "257"))
        self.invoke("streams", "pack", "eac3", source, "other.iec")
        path = self.work / "room audio.iec"
        self.assertEqual(path.read_bytes(), (self.work / "other.iec").read_bytes())
        report = json.loads(self.invoke("hdmi", "--inspect", path))["input"]
        self.assertEqual((report["source_channels"], report["source_rate_hz"]), (5, 48000))
        self.assertEqual((packed["bytes"], packed["bursts"]), (path.stat().st_size, report["periods"]))
        # The dispatcher must preserve the packer's exclusive-create failure.
        with self.assertRaises(subprocess.CalledProcessError):
            self.invoke("pack", "eac3", source, path)
        self.assertEqual(path.read_bytes(), (self.work / "other.iec").read_bytes())

    def test_stream_inspection(self):
        (self.work / "bed.mhas").write_bytes(mhas(config(19), *frames(19)))
        rows = [json.loads(line) for line in self.invoke("streams", "inspect", "mhas", "bed.mhas").splitlines()]
        self.assertEqual([row["type"] for row in rows], [6, 1, 2, 2])
        offset = 0
        for row in rows:
            self.assertEqual(row["offset"], offset)
            offset += row["bytes"]
        self.assertEqual(offset, (self.work / "bed.mhas").stat().st_size)

    def test_truehd_signals_and_indexed_reads(self):
        source = self.work / "signal file.thd"
        source.write_bytes(stream(3200))
        summary = json.loads(self.invoke("probe", source).splitlines()[-1])
        self.assertEqual((summary["nominal_samples"], summary["sample_rate"]), (3200, 48000))
        self.invoke("truehd", "decode", "--presentation", "3", source, "columns.s24le")
        expected = b"".join(b"".join((v << 14).to_bytes(3, "little", signed=True)
                                     for v in levels(i)) * 40 for i in range(80))
        self.assertEqual((self.work / "columns.s24le").read_bytes(), expected)
        (self.work / "ranges").write_text("3120 80\n35 72\n", encoding="ascii")
        self.invoke("truehd", "seek", "--presentation", "3", "--ranges", "ranges", source, "slice.f32le")
        selected = [*range(3120, 3200), *range(35, 107)]
        values = b"".join(struct.pack("<3f", *(v / 512 for v in levels(i // 40))) for i in selected)
        self.assertEqual((self.work / "slice.f32le").read_bytes(), values)

    def test_capabilities_and_render(self):
        caps = json.loads(self.invoke("capabilities", "--library-path"))
        self.assertTrue(Path(caps["library_path"]).is_file())
        self.assertTrue(caps["features"]["truehd_decode"])
        if caps["features"]["truehd_render"]:
            (self.work / "input.thd").write_bytes(stream(3200))
            self.invoke("truehd", "render", "--target", "5.1", "input.thd", "audio.f32le")
            raw = (self.work / "audio.f32le").read_bytes()
            self.assertEqual(len(raw), 3200 * 6 * 4)
            self.assertTrue(any(raw))


if __name__ == "__main__":
    tool = Path(sys.argv.pop(1)).resolve()
    unittest.main()
