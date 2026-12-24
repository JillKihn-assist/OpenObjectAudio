# SPDX-License-Identifier: Apache-2.0
"""End-to-end tests for the native AC-3/E-AC-3 front end."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import (eac3_crc, ebml, ec3_specific_box, matroska, matroska_tracks,
                       mkv_audio, mp4_tracks, put_bits, wav_payload, wave_with_fact)
from coded_mp4_fixture import FTYP, movie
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
        self.assertEqual(call.returncode, 0 if success else 1, call.stderr.decode())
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

    def test_movie_edits_use_media_and_movie_clocks(self):
        frames = [ROOM.read_bytes()] * 2
        raw = self.work / "audio"
        raw.write_bytes(b"".join(frames))
        pcm = wav_payload(self.convert(raw, "decode", "--base"))
        stride = 5 * 4
        self.assertEqual(len(pcm), 3072 * stride)
        self.assertTrue(any(pcm))

        def convert(edits, *, fragmented=False, mov=False):
            source = self.work / "movie"
            data, _ = movie(frames, [2880, 2880], b"ec-3", ec3_specific_box(frames),
                            scale=90000, channels=5, movie_scale=48000, edits=edits,
                            start=0 if fragmented else None, offset_delta=-len(FTYP) if mov else 0)
            source.write_bytes(data[len(FTYP):] if mov else data)
            # Track zero is unrelated PCM.
            return wav_payload(self.convert(source, "decode", "--base", "--stream", "1",
                                            "--overwrite", output="movie.wav"))

        self.assertEqual(convert([(2880, 360)], mov=True), pcm[192 * stride:])
        self.assertEqual(convert([(0, 360)], fragmented=True), pcm[192 * stride:])
        # A fractional origin, a replay and three empty edits.
        edits = [(13, -1), (48, 2880), (9, -1), (12, 1), (48, 2880), (4, -1)]
        second = pcm[1536 * stride:1584 * stride]
        self.assertEqual(convert(edits), bytes(13 * stride) + second + bytes(9 * stride)
                         + pcm[stride:13 * stride] + second + bytes(4 * stride))

    def test_movie_end_inside_final_access_unit(self):
        frames = [ROOM.read_bytes()] * 2
        source = self.work / "movie"
        raw = self.work / "raw"
        raw.write_bytes(b"".join(frames))
        pcm = wav_payload(self.convert(raw, "decode", "--base"))
        for last, duration, expected in ((2880, 5220, 2784), (2699, 5760, 2976), (2880, 0, 3072)):
            with self.subTest(last=last, duration=duration):
                data, _ = movie(frames, [2880, last], b"ec-3", ec3_specific_box(frames),
                                scale=90000, channels=5, edits=[])
                payload = bytearray(data)
                struct.pack_into(">I", payload, payload.rindex(b"mdhd") + 20, duration)
                source.write_bytes(payload)
                out = self.convert(source, "decode", "--base", "--overwrite", output="trimmed.wav")
                self.assertEqual(wav_payload(out), pcm[:expected * 5 * 4])

    def test_rounded_movie_end_preserves_the_last_access_unit(self):
        frames = [ROOM.read_bytes()] * 4
        source = self.work / "movie"
        raw = self.work / "raw"
        raw.write_bytes(b"".join(frames))
        pcm = wav_payload(self.convert(raw, "decode", "--base"))
        # 6144 samples span 128.128 media ticks. Tick 128 is the rounded
        # boundary, while a cut at tick 127 leaves 6090 samples.
        for start in (None, 0):
            for edits in ([], [(6144, 0)]):
                with self.subTest(fragmented=start is not None, edits=edits):
                    data, _ = movie(frames, [32] * 4, b"ec-3", ec3_specific_box(frames), scale=1001,
                                    channels=5, edits=edits, movie_scale=48000, start=start)
                    source.write_bytes(data)
                    out = self.convert(source, "decode", "--base", "--overwrite", output="edited.wav")
                    self.assertEqual(wav_payload(out), pcm)
        data, _ = movie(frames, [32, 32, 32, 31], b"ec-3", ec3_specific_box(frames), scale=1001,
                        channels=5, edits=[], movie_scale=48000)
        source.write_bytes(data)
        out = self.convert(source, "decode", "--base", "--overwrite", output="edited.wav")
        self.assertEqual(wav_payload(out), pcm[:6090 * 5 * 4])

    def test_stream_and_programme_have_independent_indices(self):
        frame = ROOM.read_bytes()
        alternate = bytearray(frame)
        put_bits(alternate, 18, 3, 1)
        alternate[-2:] = eac3_crc(alternate).to_bytes(2, "big")
        sample = frame + alternate
        raw = self.work / "programmes"
        raw.write_bytes(sample * 2)
        args = ("decode", "--base", "--programme", "1")
        pcm = wav_payload(self.convert(raw, *args))
        source = self.work / "tracks"
        stride = 5 * 4
        self.assertEqual(len(pcm), 3072 * stride)
        track = mkv_audio(channels=5)
        for data in (
                mp4_tracks([([frame], None, 1536, 48000), ([sample] * 2, 0, 1152, 48000)]),
                matroska_tracks([track, track], [(1, 0, frame, 0), (2, 0, [sample] * 2, 40_000_000, "fixed", 64)])):
            source.write_bytes(data)
            # Stream zero carries only programme zero.
            for selection in ((), ("--stream", "2"), ("--stream", "0", "--programme", "1")):
                out = self.convert(source, "decode", "--base", *selection, output="ambiguous.wav", success=False)
                self.assertFalse(out.exists())
            out = self.convert(source, *args, "--stream", "1", "--overwrite", output="selected.wav")
            self.assertEqual(wav_payload(out), pcm[:1152 * stride])

    def test_matroska_delay_and_block_trims_use_the_coded_rate(self):
        # At 48 kHz 11 us rounds to one sample. The track declares 44.1 kHz.
        frame = (HERE / "c_api_mono.ac3").read_bytes()
        track = mkv_audio(b"A_AC3", codec_delay_ns=11_000).replace(
            ebml("b5", struct.pack(">d", 48000)), ebml("b5", struct.pack(">d", 44100)))
        source = self.work / "audio.mka"
        raw = self.work / "raw.ac3"
        raw.write_bytes(frame * 4)
        pcm = wav_payload(self.convert(raw, "decode", "--base"))
        self.assertEqual(len(pcm), 6144 * 4)
        for mode in ("fixed", "ebml", "xiph"):
            for trim in (11_000, 10_000_000, 40_000_000):
                with self.subTest(mode=mode, trim=trim):
                    blocks = [(1, 0, [frame] * 2, trim, mode, 64), (1, 64, [frame] * 2, -trim, mode, 64)]
                    source.write_bytes(matroska_tracks([track], blocks))
                    out = self.convert(source, "decode", "--base", "--overwrite", output="mkv.wav")
                    count = round(trim * 48000 / 1e9)
                    self.assertEqual(wav_payload(out), pcm[4:(3072 - count) * 4] + pcm[(3072 + count) * 4:])

    def test_matroska_header_stripping_and_overlapping_delay(self):
        frame = ROOM.read_bytes()
        raw, source = self.work / "raw", self.work / "input"
        raw.write_bytes(frame * 4)
        pcm = wav_payload(self.convert(raw, "decode", "--base"))
        compression = ebml("5034", ebml("4254", b"\x03") + ebml("4255", frame[:2]))
        track = mkv_audio(channels=5, codec_delay_ns=40_000_000) + ebml("6d80", ebml("6240", compression))
        laces = [frame[2:], frame[2:] + frame]
        source.write_bytes(matroska_tracks([track], [(1, 0, laces, -35_000_000, "xiph", 96),
                                                    (1, 96, frame[2:], 1_000_000)]))
        result = self.convert(source, "decode", "--base", output="timed.wav")
        self.assertEqual(wav_payload(result), pcm[1920 * 20:-48 * 20])

    def test_matroska_partial_syncframe_belongs_to_its_start_block(self):
        frame = ROOM.read_bytes()
        raw, source = self.work / "raw", self.work / "input"
        raw.write_bytes(frame * 2)
        pcm = wav_payload(self.convert(raw, "decode", "--base"))
        source.write_bytes(matroska([(0, frame[:3], 1_000_000), (32, frame[3:] + frame, -2_000_000)]))
        out = self.convert(source, "decode", "--base", output="timed.wav")
        self.assertEqual(wav_payload(out), pcm[:1488 * 20] + pcm[1632 * 20:])

    def test_invalid_container_ranges_preserve_destination(self):
        frame = ROOM.read_bytes()
        source, output = self.work / "input", self.work / "out.wav"
        output.write_bytes(b"previous")
        for data in (mp4_tracks([([frame], 1530, 7, 48000)]),
                     mp4_tracks([([frame * 2], 0, 1536, 48000)]),
                     matroska([(0, frame, 0), (32, [frame] * 2, 65_000_000, "ebml", 64)])):
            source.write_bytes(data)
            self.convert(source, "decode", "--base", "--overwrite", success=False)
            self.assertEqual(output.read_bytes(), b"previous")
            self.assertEqual(set(self.work.iterdir()), {source, output})

    def test_container_scene_and_render_crop_each_joc_configuration(self):
        if not features["joc"]:
            self.skipTest("requires JOC tables")
        frames = [ROOM.read_bytes()] * 2
        raw, source = self.work / "raw.ec3", self.work / "container"
        raw.write_bytes(b"".join(frames))
        modes = [(("decode", "--scene"), 2)]
        if features["oamd_render"]:
            modes += [(("render", "--target", "7.1.4"), 12)]
        if features["oamd_binaural"]:
            modes += [(("render", "--target", "binaural"), 2)]
        for args, channels in modes:
            with self.subTest(args=args):
                reference = wav_payload(self.convert(raw, *args, "--overwrite"))
                stride = channels * 4
                self.assertEqual(len(reference), 5376 * stride)
                # Each reset has 577 samples of JOC preroll and 575 of decay.
                media = b"".join(reference[(i + 577) * stride:(i + 577 + 1536) * stride] for i in (0, 2688))
                self.assertTrue(any(media))
                for data in (mp4_tracks([(frames, 192, 2784, 90000)]),
                             matroska([(0, frames, 2_000_000, "fixed", 64)], codec_delay_ns=4_000_000)):
                    source.write_bytes(data)
                    out = self.convert(source, *args, "--overwrite", output="timed.wav")
                    self.assertEqual(wav_payload(out), media[192 * stride:2976 * stride])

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
