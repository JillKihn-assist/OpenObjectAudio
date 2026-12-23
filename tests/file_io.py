# SPDX-License-Identifier: Apache-2.0
"""File cursors against independent CLI rendering of the authored JOC room signal."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from threading import Barrier
import unittest

from cli_tests import ROOM_44100, eac3_crc, ebml, matroska, matroska_tracks, mkv_audio, mkv_block, put_bits
from python_wrapper_tests import preload_sanitizer, wav_planes

ROOM = Path(__file__).with_name("c_api_room.ec3")
AU = 1536
# The CLI keeps the full JOC filter response on raw input. Matroska addresses codec-valid samples.
LEAD, TAIL = 577, 575


def patch_frame(source, *fields):
    data = bytearray(source)
    for offset, width, value in fields:
        put_bits(data, offset, width, value)
    data[-2:] = eac3_crc(data).to_bytes(2, "big")
    return bytes(data)


def interval(planes, first, end):
    return [p[first:end] for p in planes]


class FileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        caps = lib.capabilities()
        if not (caps["joc"] and caps["oamd_render"]):
            raise unittest.SkipTest("requires native JOC rendering")
        cls.binaural = caps["oamd_binaural"]
        rows = subprocess.check_output([cli, "inspect", ROOM]).splitlines()
        frame, = (r for r in map(json.loads, rows) if r["type"] == "frame")
        sequence = frame["inspect_joc_source"]["source_bit_offset"] + 20
        cls.oamd_bit = frame["inspect_oamd_source"]["source_bit_offset"]
        cls.bed_mask = cls.oamd_bit + 16
        trim, = (item for item in frame["controls"] if item["trim_present"])
        cls.warp_bit = cls.oamd_bit + trim["body_bit_offset"]
        room = ROOM.read_bytes()
        cls.units = [patch_frame(room, (sequence, 10, i)) for i in range(6)]

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        self.raw = self.work / "continuous.ec3"
        self.raw.write_bytes(b"".join(self.units))

    def reference(self, layout, programme=0):
        path = self.work / f"reference-{layout}.wav"
        subprocess.run([cli, "render", self.raw, "--target", layout, "--programme", str(programme), "-o", path],
                       check=True, stdout=subprocess.DEVNULL)
        rows = map(json.loads, path.with_suffix(".wav.jsonl").read_text().splitlines())
        segments = [r for r in rows if r["type"] == "segment"]
        names = [s["name"] for s in segments[0]["speakers"]]
        planes = wav_planes(path)
        for segment in segments[1:]:
            for channel, samples in zip(planes, wav_planes(self.work / segment["file"])):
                channel.extend(samples)
        self.assertTrue(any(map(any, planes)))
        return names, planes

    def read_block(self, audio, expected, pos, count):
        block = audio.read(count)
        self.assertIsNotNone(block, f"early EOF at sample {pos}")
        self.assertEqual(block.start_sample, pos)
        self.assertTrue(0 < block.sample_count <= count)
        self.assertEqual(len(block.planes), len(expected))
        for channel, (plane, ref) in enumerate(zip(block.planes, expected)):
            self.assertEqual(plane.typecode, "f")
            self.assertEqual(len(plane), block.sample_count)
            self.assertEqual(plane, ref[pos:pos + block.sample_count], f"channel {channel} at sample {pos}")
        return block

    def drain(self, audio, expected, pos=0, size=509):
        while pos < len(expected[0]):
            pos += self.read_block(audio, expected, pos, size).sample_count
        self.assertIsNone(audio.read(size))
        self.assertEqual(audio.frame_count, len(expected[0]))

    def check_failed_reads(self, audio, first):
        for _ in range(2):
            with self.assertRaises(ooa.Error) as retry:
                audio.read(4096)
            self.assertEqual(retry.exception.diagnostic, first.diagnostic)

    def test_raw_read_sizes_and_owned_blocks(self):
        for layout, size in (("2.0", 73), ("5.1", 509), ("5.1.2", 1536), ("5.1.4", 2047),
                             ("7.1", 1024), ("7.1.2", 127), ("7.1.4", 1024), ("7.1.6", 1025),
                             ("9.1.4", 511), ("9.1.6", 32768)):
            with self.subTest(layout=layout):
                names, ref = self.reference(layout)
                self.assertEqual(len(ref[0]), LEAD + AU * len(self.units) + TAIL)
                with lib.open(self.raw, layout=layout) as audio:
                    self.assertEqual((audio.stream, audio.programme, audio.sample_rate), (0, 0, 48000))
                    self.assertEqual([s.name for s in audio.speakers], names)
                    with self.assertRaises(ValueError):
                        audio.read(0)
                    held = self.read_block(audio, ref, 0, 1103)
                    self.drain(audio, ref, held.sample_count, size)
                    self.assertIsNone(audio.read(1))
                self.assertEqual(list(held.planes), interval(ref, 0, held.sample_count))
                audio.close()
                with self.assertRaises(ooa.ClosedError):
                    audio.read(1)

    def test_stream_and_programme_selection(self):
        # First programme maps to sides, second to top rears. Only track 3 carries both.
        video = ebml("83", b"\x01") + ebml("86", b"V_VP8") + ebml("e0", ebml("b0", b"\x10") + ebml("ba", b"\x10"))
        tracks = [video, mkv_audio(language="eng"), mkv_audio(language="jpn", title="日本語", default=False)]
        blocks = []
        for i, frame in enumerate(self.units):
            sides = patch_frame(frame, (self.bed_mask, 10, 1 << 3))
            pair = sides + patch_frame(frame, (18, 3, 1))
            blocks.extend([(2, i * 32, sides, 0), (3, i * 32, pair, 0)])
        path = self.work / "tracks.mkv"
        path.write_bytes(matroska_tracks(tracks, blocks))
        directory = lib.probe(path)
        selected = lib.probe(path, stream=2)
        single = lib.probe(path, stream=2, programme=1)
        self.assertEqual([(s.index, s.codec, s.language, s.sample_rate) for s in directory.streams],
                         [(1, "eac3", "eng", 48000), (2, "eac3", "jpn", 48000)])
        self.assertEqual(directory.streams[1].title, "日本語")
        self.assertEqual(directory.programmes, ())
        self.assertEqual([(p.stream, p.programme, p.sample_rate) for p in selected.programmes],
                         [(2, 0, 48000), (2, 1, 48000)])
        self.assertEqual(single.programmes, selected.programmes[1:])
        for selection in ({}, {"stream": 0}, {"stream": 1, "programme": 1}):
            with self.subTest(selection=selection), self.assertRaises(ooa.Error):
                lib.open(path, layout="7.1.4", **selection)

        # Keep the native programme ID and encoded bytes identical to the selected track.
        self.raw.write_bytes(b"".join(payload for track, _, payload, _ in blocks if track == 3))
        _, ref = self.reference("7.1.4", programme=1)
        expected = interval(ref, LEAD, -TAIL)
        self.assertEqual([i for i, plane in enumerate(expected) if any(plane)], [10, 11])
        with lib.open(path, stream=2, programme=1, layout="7.1.4") as audio:
            self.assertEqual((audio.stream, audio.programme), (2, 1))
            self.drain(audio, expected)
        result = lib.render_file(path, self.work / "programme.wav", stream=2, programme=1, layout="7.1.4")
        self.assertEqual(result.frame_count, len(expected[0]))
        self.assertEqual(wav_planes(result.path), expected)

    def test_automatic_selection_skips_unsupported_audio(self):
        path = self.work / "single-candidate.mka"
        path.write_bytes(matroska_tracks(
            [mkv_audio(b"A_PCM/INT/LIT"), mkv_audio(default=False)],
            [(1, 0, bytes(32), 0), (2, 0, self.units, 0, "fixed", 192)]))
        with self.assertRaises(ooa.Error) as unsupported:
            lib.open(path, layout="2.0", stream=0)
        self.assertEqual(unsupported.exception.status_name, "unsupported")
        _, ref = self.reference("2.0")
        with lib.open(path, layout="2.0") as audio:
            self.assertEqual(audio.stream, 1)
            self.drain(audio, interval(ref, LEAD, -TAIL))

    def test_laced_block_edges_and_codec_delay(self):
        _, ref = self.reference("5.1")
        # Each 40 ms trim crosses a 32 ms packet. The 2 ms CodecDelay overlaps the head trim.
        kept = interval(ref, LEAD + 1920, -TAIL - 1920)
        for mode in ("fixed", "xiph", "ebml"):
            with self.subTest(mode=mode):
                path = self.work / f"{mode}.mka"
                path.write_bytes(matroska([(0, self.units[:3], -40_000_000, mode, 96),
                                           (96, self.units[3:], 40_000_000, mode, 96)],
                                          codec_delay_ns=2_000_000))
                with lib.open(path, layout="5.1") as audio:
                    self.drain(audio, kept)
                    self.assertEqual(audio.seek(sample=2679), 2679)
                    self.drain(audio, kept, 2679, 2048)

        path = self.work / "delay.mka"
        path.write_bytes(matroska([(0, self.units, -1_000_000, "fixed", 192)], codec_delay_ns=2_000_000))
        with lib.open(path, layout="5.1") as audio:
            self.drain(audio, interval(ref, LEAD + 96, -TAIL))

    def test_codec_delay_uses_decoded_rate(self):
        _, ref = self.reference("5.1")
        # 11 µs rounds to zero at the declared rate, one sample at the coded rate.
        for delay, padding, skip in ((60_000_000, -1_000_000, 2880), (11_000, 0, 1)):
            with self.subTest(delay_ns=delay):
                track = mkv_audio(codec_delay_ns=delay).replace(
                    ebml("b5", struct.pack(">d", 48000)), ebml("b5", struct.pack(">d", 44100)))
                path = self.work / "clock.mka"
                path.write_bytes(matroska_tracks([track], [(1, 0, self.units, padding, "fixed", 192)]))
                self.assertEqual(lib.probe(path).streams[0].sample_rate, 44100)
                with lib.open(path, layout="5.1") as audio:
                    self.assertEqual(audio.sample_rate, 48000)
                    self.drain(audio, interval(ref, LEAD + skip, -TAIL))

    def test_seek_rejects_replaced_source_and_retains_pending_pcm(self):
        _, ref = self.reference("7.1.4")
        # A different bed assignment with matching stream, rate, byte length and mtime.
        replacement = self.work / "sides.ec3"
        replacement.write_bytes(b"".join(patch_frame(u, (self.bed_mask, 10, 1 << 3)) for u in self.units))
        stamp = self.raw.stat()
        os.utime(replacement, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        with lib.open(self.raw, layout="7.1.4") as audio:
            pos = self.read_block(audio, ref, 0, 127).sample_count
            try:
                replacement.replace(self.raw)
            except PermissionError:
                if sys.platform == "win32":
                    self.skipTest("Windows denies replacing this open file")
                raise
            with self.assertRaises(ooa.Error):
                audio.seek(sample=256)
            self.drain(audio, ref, pos)

    def test_seek_preserves_unread_pcm_on_failure_and_cancellation(self):
        _, ref = self.reference("5.1")
        end = len(ref[0])
        with lib.open(self.raw, layout="5.1") as audio:
            pos = self.read_block(audio, ref, 0, 777).sample_count
            with self.assertRaises(ooa.Error):
                audio.seek(sample=end + 1)
            pos += self.read_block(audio, ref, pos, 17).sample_count
            with self.assertRaises(ooa.Error) as cancelled:
                audio.seek(sample=end - 1, cancel=lambda: True)
            self.assertEqual(cancelled.exception.status, -1000)
            calls = 0

            def after_preroll():
                nonlocal calls
                calls += 1
                return calls >= 8

            with self.assertRaises(ooa.Error) as interrupted:
                audio.seek(sample=end - 1, cancel=after_preroll)
            self.assertEqual(interrupted.exception.status, -1000)

            with self.assertRaises(RuntimeError) as reentrant:
                audio.seek(sample=end - 1, cancel=audio.close)
            self.assertIs(type(reentrant.exception), RuntimeError)
            self.drain(audio, ref, pos)
            self.assertEqual(audio.seek(sample=1), 1)
            self.assertEqual(audio.seek(sample=end), end)
            self.assertIsNone(audio.read(1024))
            self.assertEqual(audio.seek(seconds=3071.75 / 48000), 3071)
            self.drain(audio, ref, 3071, 4096)
            self.assertEqual(audio.seek(sample=0), 0)
            self.read_block(audio, ref, 0, 31)

    def test_configuration_boundary_and_fixed_rate(self):
        # Repeating the JOC sequence count starts a new configuration with its own filter tail.
        self.raw.write_bytes(ROOM.read_bytes() * 2)
        _, ref = self.reference("5.1")
        self.assertEqual(len(ref[0]), 2 * (LEAD + AU + TAIL))
        with lib.open(self.raw, layout="5.1") as audio:
            self.drain(audio, ref)

        with lib.open(ROOM_44100, layout="5.1") as other_rate:
            self.assertEqual(other_rate.sample_rate, 44100)
            self.assertTrue(other_rate.read(AU).sample_count)
        self.raw.write_bytes(ROOM.read_bytes() + ROOM_44100.read_bytes())
        with lib.open(self.raw, layout="5.1") as audio:
            pos = self.read_block(audio, ref, 0, 127).sample_count
            with self.assertRaises(ooa.Error):
                self.drain(audio, ref, pos)

    def test_binaural_delay_across_disjoint_cuts(self):
        if not self.binaural:
            self.skipTest("requires native JOC binaural rendering")
        names, ref = self.reference("binaural")
        path = self.work / "gap.mka"
        path.write_bytes(matroska([(0, self.units[0], 16_000_000), (32, self.units[1], -15_000_000),
                                    *[(32 * i, self.units[i], 0) for i in range(2, len(self.units))]]))
        expected = [p[LEAD:LEAD + 768] + p[LEAD + 2256:-TAIL] for p in ref]
        with lib.open(path, layout="binaural") as audio:
            self.assertEqual([s.name for s in audio.speakers], names)
            self.drain(audio, expected)
            self.assertEqual(audio.seek(sample=767), 767)
            self.drain(audio, expected, 767)

    def test_failed_render_stays_failed_through_the_filter_tail(self):
        # The default 5.1.4 renderer rejects warp for beds. Neither its tail
        # nor a subsequent decoder EOF can turn that failure into clean EOF.
        self.raw.write_bytes(patch_frame(self.units[0], (self.warp_bit, 2, 1)))
        with lib.open(self.raw, layout="5.1.4") as audio:
            with self.assertRaises(ooa.Error) as failure:
                audio.read(4096)
            self.check_failed_reads(audio, failure.exception)
            self.assertEqual(failure.exception.status_name, "unsupported")
            diagnostic = failure.exception.diagnostic
            self.assertEqual((diagnostic["byte"], diagnostic["bit"]), (0, self.oamd_bit))
            # OOA_STAGE_OAMD_RENDER and OamdRenderError::unsupported_warp.
            self.assertEqual((diagnostic["core_stage"], diagnostic["detail"]), (10, 17))

    def test_elementary_error_locations_inside_matroska(self):
        for bad, payload, status in ((4, bytes(len(self.units[4])), -6), (5, self.units[5][:-20], -7)):
            with self.subTest(status=status):
                path = self.work / "broken-frame.mka"
                blocks = [(i * 32, u, 0) for i, u in enumerate(self.units)]
                blocks[bad] = (bad * 32, payload, 0)
                path.write_bytes(matroska(blocks))
                with lib.open(path, layout="2.0") as audio:
                    self.assertIsNotNone(audio.read(128))
                    with self.assertRaises(ooa.Error) as failure:
                        while audio.read(4096) is not None:
                            pass
                    self.assertEqual(failure.exception.status, status)
                    diagnostic = failure.exception.diagnostic
                    self.assertEqual(diagnostic["stage"], "framing")
                    self.assertEqual(diagnostic["byte"], sum(map(len, self.units[:bad])))
                    self.check_failed_reads(audio, failure.exception)

    def test_midstream_damage_is_local_to_selected_cursor(self):
        _, ref = self.reference("2.0")
        expected = interval(ref, LEAD, -TAIL)
        blocks = [(track, i * 32, unit, 0) for i, unit in enumerate(self.units[:-2]) for track in (1, 2)]
        blocks.extend((track, 128, self.units[-2:], 0, "fixed", 64) for track in (1, 2))
        data = bytearray(matroska_tracks([mkv_audio(), mkv_audio()], blocks))
        # The first track's last Block payload cannot divide into five equal laces.
        damaged = data.index(mkv_block(1, 128, self.units[-2:], "fixed"))
        data[damaged + 4] = 4
        path = self.work / "damaged.mka"
        path.write_bytes(data)
        # Probing the first AU succeeds. The malformed final Block must fail during playback.
        self.assertEqual(lib.probe(path, stream=0).programmes[0].programme, 0)
        ready = Barrier(2, timeout=15)

        def play(stream):
            with lib.open(path, layout="2.0", stream=stream) as audio:
                pos = self.read_block(audio, expected, 0, 127).sample_count
                ready.wait()
                if stream == 0:
                    with self.assertRaises(ooa.Error):
                        audio.seek(sample=len(expected[0]) - 1)
                    pos += self.read_block(audio, expected, pos, 129).sample_count
                    with self.assertRaises(ooa.Error) as failure:
                        self.drain(audio, expected, pos)
                    self.check_failed_reads(audio, failure.exception)
                    diagnostic = failure.exception.diagnostic
                    self.assertEqual((diagnostic["stage"], diagnostic["byte"]), ("demux", damaged))
                    self.assertEqual(audio.seek(sample=17), 17)
                    self.read_block(audio, expected, 17, 127)
                else:
                    self.drain(audio, expected, pos)

        with ThreadPoolExecutor(2) as pool:
            list(pool.map(play, (0, 1)))

        before = set(self.work.iterdir())
        with self.assertRaises(ooa.Error):
            lib.render_file(path, self.work / "broken.wav", layout="2.0", stream=0)
        self.assertEqual(set(self.work.iterdir()), before)

    def test_export_interval_is_independent_and_exclusive(self):
        names, ref = self.reference("7.1.4")
        self.raw = self.raw.rename(self.work / "房间 音轨.ec3")
        dst = self.work / "试听 片段.wav"
        with lib.open(self.raw, layout="7.1.4") as audio:
            pos = self.read_block(audio, ref, 0, 211).sample_count
            result = lib.render_file(self.raw, dst, layout="7.1.4", start_sample=1529, frame_count=3001)
            self.assertEqual((result.path, result.sample_rate, result.frame_count), (dst, 48000, 3001))
            self.assertEqual([s.name for s in result.speakers], names)
            self.assertEqual(wav_planes(dst), interval(ref, 1529, 4530))
            self.drain(audio, ref, pos)
        before = dst.read_bytes()
        with self.assertRaises(ooa.Error):
            lib.render_file(self.raw, dst, layout="2.0")
        self.assertEqual(dst.read_bytes(), before)
        files = set(self.work.iterdir())
        with self.assertRaises(ooa.Error):
            lib.render_file(self.raw, self.work / "overrun.wav", layout="7.1.4",
                            start_sample=len(ref[0]) - 31, frame_count=32)
        self.assertEqual(set(self.work.iterdir()), files)


if __name__ == "__main__":
    binary, package, cli = sys.argv[1:4]
    preload_sanitizer(binary)
    sys.path.insert(0, package)
    import ooa

    lib = ooa.Library(binary)
    unittest.main(argv=[__file__, *sys.argv[4:]])
