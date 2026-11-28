# SPDX-License-Identifier: Apache-2.0
"""Headless file/ABI consumer tests with two edits of the same synthetic AC-3 family stream."""
import argparse
import json
from fractions import Fraction
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


def box(kind, content):
    return struct.pack(">I4s", 8 + len(content), kind.encode()) + content


def full(kind, content):
    return box(kind, bytes(4) + content)


def words(*items):
    return struct.pack(">" + "I" * len(items), *items)


def mp4(payload, skip, extent, faststart=False):
    """Two equal-sized six-block samples, with a one-entry track edit at 48 kHz."""
    half = len(payload) // 2
    return mp4_tracks([([payload[:half], payload[half:]], skip, extent, 48000)], faststart)


def mp4_tracks(tracks, faststart=False, *, itun_smpb=None):
    """Interleave one-sample chunks from tracks with independent edits and time bases."""
    ftyp = box("ftyp", b"isom" + words(0) + b"isomiso6")
    extent = max(track[2] for track in tracks)
    offsets = [[] for _ in tracks]
    payload = bytearray()
    for sample_index in range(max(len(track[0]) for track in tracks)):
        for track_index, (samples, _, _, _) in enumerate(tracks):
            if sample_index < len(samples):
                offsets[track_index].append(len(payload))
                payload.extend(samples[sample_index])

    matrix = words(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    mvhd = full("mvhd", words(0, 0, 48000, extent, 65536) + b"\x01\x00" + bytes(10)
                + matrix + bytes(24) + words(len(tracks) + 1))
    hdlr = full("hdlr", words(0) + b"soun" + bytes(12) + b"audio\0")
    entry = bytes(6) + b"\x00\x01" + bytes(8) + struct.pack(">HHII", 1, 16, 0, 48000 << 16)
    stsd = full("stsd", words(1) + box("ec-3", entry + box("dec3", bytes.fromhex("0180200200"))))
    metadata = b""
    if itun_smpb is not None:
        custom = box("----", full("mean", b"com.apple.iTunes") + full("name", b"iTunSMPB")
                     + full("data", words(0) + itun_smpb))
        handler = full("hdlr", words(0) + b"mdirappl" + bytes(9))
        metadata = box("udta", full("meta", handler + box("ilst", custom)))

    def movie(first_chunk):
        track_boxes = []
        for index, (samples, skip, extent, clock) in enumerate(tracks):
            step = 1536 * clock // 48000
            tkhd = box("tkhd", words(7, 0, 0, index + 1, 0, extent) + bytes(12)
                       + b"\x01\x00\x00\x00" + matrix + bytes(8))
            edits = b"" if skip is None else box("edts", full("elst", words(1, extent, skip * clock // 48000, 65536)))
            mdhd = full("mdhd", words(0, 0, clock, len(samples) * step, 0))
            stts = full("stts", words(1, len(samples), step))
            stsc = full("stsc", words(1, 1, 1, 1))
            stsz = full("stsz", words(0, len(samples), *(len(sample) for sample in samples)))
            stco = full("stco", words(len(samples), *(first_chunk + offset for offset in offsets[index])))
            stbl = box("stbl", stsd + stts + stsc + stsz + stco)
            dref = full("dref", words(1) + box("url ", words(1)))
            minf = box("minf", full("smhd", words(0)) + box("dinf", dref) + stbl)
            track_boxes.append(box("trak", tkhd + edits + box("mdia", mdhd + hdlr + minf)))
        return box("moov", mvhd + b"".join(track_boxes) + metadata)

    if faststart:
        return ftyp + movie(len(ftyp) + len(movie(0)) + 8) + box("mdat", payload)
    return ftyp + box("mdat", payload) + movie(len(ftyp) + 8)


def ebml(tag, data):
    width = next(n for n in range(1, 9) if len(data) < (1 << (7 * n)) - 1)
    return bytes.fromhex(tag) + ((1 << (7 * width)) | len(data)).to_bytes(width, "big") + data


def matroska(blocks):
    return matroska_tracks([mkv_audio()], ((1, ms, block, padding) for ms, block, padding in blocks))


def mkv_audio(codec=b"A_EAC3", *, title=None, language=None, default=True):
    audio = ebml("e1", ebml("b5", struct.pack(">d", 48000)) + ebml("9f", b"\x01") + ebml("6264", b"\x10"))
    track = ebml("83", b"\x02") + ebml("86", codec) + ebml("88", bytes([default])) + audio
    if title is not None:
        track += ebml("536e", title.encode())
    if language is not None:
        track += ebml("22b59c", language.encode())
    return track


def matroska_tracks(tracks, blocks):
    header = ebml("1a45dfa3", ebml("4282", b"matroska") + ebml("4287", bytes([4])) + ebml("4285", bytes([2])))
    info = ebml("1549a966", ebml("2ad7b1", bytes.fromhex("0f4240")) + ebml("4d80", b"OOA") + ebml("5741", b"OOA"))
    track_table = b"".join(ebml("ae", ebml("d7", bytes([index])) + ebml("73c5", bytes([index])) + track)
                           for index, track in enumerate(tracks, start=1))
    cluster = ebml("e7", bytes([125]))
    for track, ms, block, padding_ns in blocks:
        data = bytes([0x80 | track]) + struct.pack(">hB", ms, 0) + block
        if padding_ns:
            cluster += ebml("a0", ebml("a1", data) + ebml("75a2", padding_ns.to_bytes(8, "big", signed=True)))
        else:
            cluster += ebml("a3", data)
    return header + ebml("18538067", info + ebml("1654ae6b", track_table) + ebml("1f43b675", cluster))


def compressed_wave(fmt, samples, payload):
    chunks = b"fmt " + struct.pack("<I", len(fmt)) + fmt
    chunks += b"fact" + struct.pack("<II", 4, samples)
    chunks += b"data" + struct.pack("<I", len(payload)) + payload
    return b"RIFF" + struct.pack("<I", len(chunks) + 4) + b"WAVE" + chunks


def wav_payload(path):
    content = path.read_bytes()
    offset = 12
    while offset + 8 <= len(content):
        tag, size = struct.unpack_from("<4sI", content, offset)
        offset += 8
        if tag == b"data":
            return content[offset:offset+size]
        offset += size + size % 2
    raise AssertionError("missing PCM data")


class FileConsumerTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.work = Path(self.directory.name)
        self.raw = self.work / "two.ec3"
        subprocess.run([fixture, "complete", self.raw], check=True)

    def run_cli(self, *args, ok=True):
        call = subprocess.run([cli, *map(str, args)], capture_output=True)
        if ok:
            self.assertEqual(call.returncode, 0, call.stderr.decode())
        else:
            self.assertNotEqual(call.returncode, 0)
        return call

    def rows(self, path):
        return [json.loads(row) for row in Path(str(path) + ".jsonl").read_text().splitlines()]

    def assert_wave(self, path, channels, count):
        fields = subprocess.check_output([fixture, "wave", path], text=True).split()
        self.assertEqual(list(map(int, fields[:3])), [48000, channels, count])
        return int(fields[3])

    def catalog(self, path):
        return [json.loads(row) for row in self.run_cli("tracks", path).stdout.splitlines()]

    def assert_selected_decode(self, container, single, index, count, *, explicit=True):
        wav = self.work / f"{container.stem}-{index}.wav"
        reference = self.work / f"{container.stem}-{index}-reference.wav"
        self.run_cli("decode", single, "--base", "-o", reference)
        args = ("--stream", str(index)) if explicit else ()
        self.run_cli("decode", container, *args, "--base", "-o", wav)
        self.assert_wave(wav, 1, count)
        self.assertEqual(wav_payload(wav), wav_payload(reference))
        actual, expected = self.rows(wav), self.rows(reference)
        self.assertEqual(actual[0]["stream"], index)
        for key in ("time_base", "start", "duration", "initial_padding", "trailing_padding"):
            self.assertEqual(actual[0][key], expected[0][key])
        packet_keys = ("pts", "dts", "duration_ticks", "start_sample", "sample_count",
                       "skip_samples", "discard_padding", "bytes", "elementary_offset")
        frame_keys = ("pts", "source_pts", "start_sample", "sample_count", "written")
        for kind, keys in (("packet", packet_keys), ("frame", frame_keys)):
            self.assertEqual([tuple(row[k] for k in keys) for row in actual if row["type"] == kind],
                             [tuple(row[k] for k in keys) for row in expected if row["type"] == kind])
        return wav

    def test_mkv_catalog_selects_absolute_indexes_and_track_padding(self):
        path = self.work / "languages.mka"
        a = self.raw.read_bytes()
        donor = self.work / "donor.ec3"
        subprocess.run([fixture, "donor", donor], check=True)
        b = donor.read_bytes()
        first = [(0, a[:len(a)//2], 0), (32, a[len(a)//2:], 2_000_000)]
        second = [(ms, b[i*len(b)//4:(i+1)*len(b)//4], -1_000_000 if i == 0 else 0)
                  for i, ms in enumerate((6, 38, 70, 102))]
        video = ebml("83", b"\x01") + ebml("86", b"V_VP8") + ebml("e0", ebml("b0", b"\x10") + ebml("ba", b"\x10"))
        pcm = mkv_audio(b"A_PCM/INT/LIT", title="Reference", default=False)
        english = mkv_audio(title="English", language="eng", default=False)
        japanese = mkv_audio(title="日本語", language="jpn")
        blocks = [(1, 0, bytes(32), 0)]
        for index, entries in ((3, first), (4, second)):
            blocks += [(index, *entry) for entry in entries]
        blocks.sort(key=lambda row: row[1])
        path.write_bytes(matroska_tracks([pcm, video, english, japanese], blocks))

        rows = self.catalog(path)
        self.assertEqual([r["stream"] for r in rows], [0, 1, 2, 3])
        self.assertEqual([r["media_type"] for r in rows], ["audio", "video", "audio", "audio"])
        self.assertEqual([r["codec"] for r in rows], ["pcm_s16le", "vp8", "eac3", "eac3"])
        self.assertEqual([r["codec_supported"] for r in rows], [False, False, True, True])
        self.assertEqual([r["sample_rate"] for r in rows], [48000, None, 48000, 48000])
        self.assertEqual([r["channels"] for r in rows], [1, None, 1, 1])
        self.assertEqual([r["title"] for r in rows], ["Reference", None, "English", "日本語"])
        self.assertEqual([r["language"] for r in rows[2:]], ["eng", "jpn"])
        self.assertEqual([rows[i]["default"] for i in (0, 2, 3)], [False, False, True])

        refs = [self.work / "english.mka", self.work / "japanese.mka"]
        refs[0].write_bytes(matroska(first))
        refs[1].write_bytes(matroska(second))
        a_wav = self.assert_selected_decode(path, refs[0], 2, 3072 - 96)
        b_wav = self.assert_selected_decode(path, refs[1], 3, 6144 - 48)
        self.assertNotEqual(wav_payload(a_wav)[:1024], wav_payload(b_wav)[:1024])
        inspected = [json.loads(row) for row in self.run_cli("inspect", path, "--stream", "3").stdout.splitlines()]
        self.assertEqual(inspected[0]["stream"], 3)
        self.assertEqual([r for r in inspected if r["type"] == "packet"],
                         [r for r in self.rows(b_wav) if r["type"] == "packet"])
        error = self.run_cli("inspect", path, ok=False)
        self.assertIn(b"--stream", error.stderr)
        for args in (("--stream", "-1"), ("--stream", "4"), ("--stream", "1"), ("--stream", "0"),
                     ("--stream", "99999999999999999999999"), ("--stream", "bad"), ("--stream",)):
            with self.subTest(args=args):
                sidecar = Path(str(a_wav) + ".jsonl")
                before = a_wav.read_bytes(), sidecar.read_bytes()
                self.run_cli("decode", path, "--base", "-o", a_wav, "--overwrite", *args, ok=False)
                self.assertEqual((a_wav.read_bytes(), sidecar.read_bytes()), before)

        lone = self.work / "single-candidate.mka"
        lone.write_bytes(matroska_tracks([pcm, english], [(1, 0, bytes(32), 0),
                                                         *((2, *entry) for entry in first)]))
        self.assert_selected_decode(lone, refs[0], 1, 3072 - 96, explicit=False)
        unsupported = self.work / "pcm.mka"
        unsupported.write_bytes(matroska_tracks([pcm], [(1, 0, bytes(32), 0)]))
        row, = self.catalog(unsupported)
        self.assertFalse(row["codec_supported"])
        self.run_cli("inspect", unsupported, ok=False)

    def test_track_catalog_stays_utf8_with_invalid_header_metadata(self):
        path = self.work / "invalid-title.mka"
        path.write_bytes(matroska_tracks([mkv_audio() + ebml("536e", b"\xff")], []))
        row, = self.catalog(path)
        self.assertIsNone(row["title"])
        self.assertTrue(row["codec_supported"])

    def test_mp4_selected_track_preserves_its_edit_and_clock(self):
        a = self.raw.read_bytes()
        donor = self.work / "donor.ec3"
        subprocess.run([fixture, "donor", donor], check=True)
        b = donor.read_bytes()
        tracks = [([a[:len(a)//2], a[len(a)//2:]], 127, 2441, 48000),
                  ([b[i*len(b)//4:(i+1)*len(b)//4] for i in range(4)], 43, 5711, 96000)]
        both = self.work / "two.mp4"
        both.write_bytes(mp4_tracks(tracks))
        for i, (_, skip, extent, clock) in enumerate(tracks):
            reference = self.work / f"ref-{i}.mp4"
            reference.write_bytes(mp4_tracks([tracks[i]]))
            wav = self.assert_selected_decode(both, reference, i, extent)
            rows = self.rows(wav)
            self.assertEqual(rows[0]["time_base"], [1, clock])
            packets = [row for row in rows if row["type"] == "packet"]
            self.assertEqual(packets[0]["pts"]["ticks"], -skip * clock // 48000)
            self.assertEqual(sum(row["skip_samples"] for row in packets), skip)
            raw = self.raw if i == 0 else donor
            raw_wave = self.work / f"raw-{i}.wav"
            self.run_cli("decode", raw, "--base", "-o", raw_wave)
            self.assertEqual(wav_payload(wav), wav_payload(raw_wave)[skip*4:(skip+extent)*4])

    def test_selected_scene_is_independent_from_base_track(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not caps["features"]["oamd_render"] or not caps["features"]["joc"]:
            self.skipTest("native JOC rendering unavailable")
        base = self.raw.read_bytes()
        scene = Path(__file__).with_name("c_api_room.ec3").read_bytes()
        base_blocks = [(0, base[:len(base)//2], 0), (32, base[len(base)//2:], 0)]
        scene_blocks = [(0, scene, 0)]
        path = self.work / "scene.mka"
        path.write_bytes(matroska_tracks([mkv_audio(), mkv_audio()],
                                        [(1, *base_blocks[0]), (2, *scene_blocks[0]), (1, *base_blocks[1])]))
        self.assertEqual([r["codec_supported"] for r in self.catalog(path)], [True, True])
        reference = self.work / "scene-reference.mka"
        reference.write_bytes(matroska(scene_blocks))
        for command, args in (("decode", ("--scene",)), ("render", ("--target", "5.1"))):
            wav = self.work / f"{command}.wav"
            ref = self.work / f"{command}-reference.wav"
            self.run_cli(command, reference, *args, "-o", ref)
            self.run_cli(command, path, "--stream", "1", *args, "-o", wav)
            pcm = wav_payload(wav)
            self.assertTrue(any(memoryview(pcm).cast("f")))
            self.assertEqual(pcm, wav_payload(ref))
            self.assertEqual(self.rows(wav)[0]["stream"], 1)
            sidecar = Path(str(wav) + ".jsonl")
            before = wav.read_bytes(), sidecar.read_bytes()
            self.run_cli(command, path, "--stream", "0", *args, "-o", wav, "--overwrite", ok=False)
            self.assertEqual((wav.read_bytes(), sidecar.read_bytes()), before)

    def test_mp4_metadata_padding_is_separate_from_edit_list_packet_trim(self):
        payload = self.raw.read_bytes()
        half = len(payload) // 2
        units = [payload[:half], payload[half:]]
        reference = self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        # FFmpeg exposes iTunSMPB priming in the header. With an edit list it
        # still injects the leading trim from the edit in the packet separately.
        priming = b" 00000000 00000060 00000000 00000000000017A0"
        for skip, extent in ((None, 3072), (43, 2517)):
            path = self.work / f"priming-{skip}.mp4"
            path.write_bytes(mp4_tracks([(units, skip, extent, 96000)], itun_smpb=priming))
            wav = path.with_suffix(".wav")
            self.run_cli("decode", path, "--base", "-o", wav)
            self.assert_wave(wav, 1, extent)
            rows = self.rows(wav)
            self.assertEqual(rows[0]["initial_padding"], 48)
            packets = [row for row in rows if row["type"] == "packet"]
            start = skip or 0
            self.assertEqual(sum(row["skip_samples"] for row in packets), start)
            self.assertEqual(wav_payload(wav), wav_payload(reference)[start*4:(start+extent)*4])

    def test_raw_short_groups_and_overwrite(self):
        subprocess.run([fixture, "short", self.raw], check=True)
        wav = self.work / "short.wav"
        self.run_cli("decode", self.raw, "--base", "-o", wav)
        self.assert_wave(wav, 1, 3072)
        rows = self.rows(wav)
        self.assertEqual([r["start_sample"] for r in rows if r["type"] == "frame"], [0, 256, 768, 1536, 1792, 2304])
        self.assertEqual(rows[0]["author_content_extent"], "unknown")
        self.assertTrue(any(wav_payload(wav)))
        before = wav.read_bytes()
        self.run_cli("decode", self.raw, "--base", "-o", wav, ok=False)
        self.assertEqual(wav.read_bytes(), before)
        self.run_cli("decode", self.raw, "--base", "-o", wav, "--overwrite")
        self.assertEqual(wav.read_bytes(), before)
        self.run_cli("decode", self.raw, "--base", "-o", self.raw, "--overwrite", ok=False)

    def test_native_profiles(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not caps["features"]["oamd_render"]:
            self.assertEqual(caps["native_render_profiles"], {})
            return
        self.assertEqual(caps["native_render_profile"], 1)
        self.assertEqual(caps["native_render_profiles"], {"s420-s448-v2": 1, "ooa-room-v1": 2})
        if not caps["features"]["joc"]:
            return
        source = Path(__file__).with_name("c_api_room.ec3")
        waves = []
        for name, profile in ((None, 1), ("s420-s448-v2", 1), ("ooa-room-v1", 2)):
            wav = self.work / f"{name}.wav"
            args = ("--native-profile", name) if name else ()
            self.run_cli("render", source, "--target", "5.1", *args, "-o", wav)
            self.assert_wave(wav, 6, 2688)
            frames = [r for r in self.rows(wav) if r["type"] == "frame"]
            self.assertEqual([r["render"]["native_profile"] for r in frames], [profile, profile])
            waves.append(memoryview(wav_payload(wav)).cast("f"))
        default, explicit_v2, room = waves
        self.assertEqual(default, explicit_v2)
        for ch in (4, 5):
            self.assertLess(min(room[ch::6]), -0.01)
            self.assertGreater(max(room[ch::6]), 0.01)
        self.assertLess(max(abs(a * 10 ** (-6 / 20) - b) for a, b in zip(default[4::6], room[4::6])), 1e-7)
        self.assertEqual(room[5::6], default[5::6])
        refused = self.work / "refused.wav"
        for args in (("--native-profile", "unknown"), ("--base", "--native-profile", "ooa-room-v1")):
            self.run_cli("render", source, "--target", "5.1", *args, "-o", refused, ok=False)
            self.assertFalse(refused.exists())

    def test_ac3_core_and_dependent_keep_both_signals(self):
        pcm = {}
        for mode in ["ac3", "donor", "dependent"]:
            path = self.work / (mode + ".ec3")
            wav = path.with_suffix(".wav")
            subprocess.run([fixture, mode, path], check=True)
            self.run_cli("decode", path, "--base", "-o", wav)
            self.assert_wave(wav, 2 if mode == "dependent" else 1, 6144)
            pcm[mode] = wav_payload(wav)
        a = memoryview(pcm["ac3"]).cast("f")
        b = memoryview(pcm["donor"]).cast("f")
        stereo = memoryview(pcm["dependent"]).cast("f")
        self.assertNotEqual(a, b)
        self.assertEqual(stereo[::2], a)
        self.assertEqual(stereo[1::2], b)
        segment = next(row for row in self.rows(self.work / "dependent.wav") if row["type"] == "segment")
        self.assertEqual([s["name"] for s in segment["speakers"]], ["centre", "surround_left"])

    def test_container_edits_apply_once(self):
        output = self.work / "reference.wav"
        self.run_cli("decode", self.raw, "--base", "-o", output)
        ref = wav_payload(output)
        for skip, length in [(0, 3072), (127, 2441)]:
            path = self.work / f"view-{skip}.mp4"
            path.write_bytes(mp4(self.raw.read_bytes(), skip, length))
            wav = path.with_suffix(".wav")
            self.run_cli("decode", path, "--base", "-o", wav)
            self.assert_wave(wav, 1, length)
            self.assertEqual(wav_payload(wav), ref[skip*4:(skip+length)*4])
            rows = self.rows(wav)
            packets = [r for r in rows if r["type"] == "packet"]
            self.assertEqual([r["pts"]["ticks"] for r in packets], [-skip, 1536-skip])
            self.assertEqual([r["file_position"] for r in packets], [32, 32+self.raw.stat().st_size//2])
            self.assertEqual(sum(r["skip_samples"] for r in packets), skip)

    def test_missing_indexed_packet_keeps_complete_export(self):
        payload = self.raw.read_bytes()
        path = self.work / "faststart.mp4"
        path.write_bytes(mp4(payload, 0, 3072, faststart=True))
        wav = path.with_suffix(".wav")
        self.run_cli("decode", path, "--base", "-o", wav)
        self.assert_wave(wav, 1, 3072)
        sidecar = Path(str(wav) + ".jsonl")
        original = wav.read_bytes(), sidecar.read_bytes()
        with path.open("r+b") as f:
            f.truncate(path.stat().st_size - len(payload) // 2)
        self.run_cli("decode", path, "--base", "-o", wav, "--overwrite", ok=False)
        self.assertEqual((wav.read_bytes(), sidecar.read_bytes()), original)

    def test_source_marker_at_frame_info_prefix_boundary(self):
        path = self.work / "prefixes.jsonl"
        subprocess.run([fixture, "marker-prefixes", path], check=True)
        shorter, complete = (json.loads(line) for line in path.read_text().splitlines())
        self.assertEqual((shorter["au"], complete["au"]), (0, 0))
        self.assertIsNone(shorter["eac3_extension_type_a"])
        self.assertIs(complete["eac3_extension_type_a"], True)

    def test_update_fields_match_motion_kind(self):
        subprocess.run([fixture, "native", self.raw], check=True)
        rows = [json.loads(line) for line in self.run_cli("inspect", self.raw).stdout.splitlines()]
        frame, joc, oamd, standalone = (r for r in rows if r["type"] == "frame")
        for decoded in (frame, standalone):
            self.assertTrue(decoded["joc_decoded"])
            clip, = (g for g in decoded["gains"] if g["kind"] == 0)
            self.assertEqual((clip["raw_x"], clip["raw_y"], clip["policy"]), (5, 17, 0))
            self.assertFalse(clip["applied"])
            self.assertTrue(all(clip[k] is None for k in ("linear", "start_linear", "begin_sample", "end_sample")))
        self.assertFalse(standalone["oamd_decoded"])
        self.assertFalse(any(g["kind"] == 0 for g in joc["gains"]))
        joc_location = {"blob_index": 0, "source_byte_offset": 0, "source_bit_offset": 6013,
                        "bit_count": 72, "word_swapped": False, "error_bit": None}
        oamd_location = {**joc_location, "source_bit_offset": 5853, "bit_count": 120}
        self.assertEqual(frame["inspect_joc_source"], joc_location)
        self.assertEqual(frame["inspect_oamd_source"], oamd_location)
        self.assertEqual(joc["inspect_joc_source"],
                         {**joc_location, "source_byte_offset": 768, "word_swapped": True, "error_bit": 6013})
        self.assertIsNotNone(joc["joc_error"])
        self.assertIsNone(joc["inspect_oamd_source"])
        self.assertEqual(oamd["inspect_oamd_source"],
                         {**oamd_location, "source_byte_offset": 1536, "error_bit": 5853})
        self.assertIsNotNone(oamd["oamd_error"])
        self.assertIsNone(oamd["inspect_joc_source"])
        self.assertTrue(frame["oamd_decoded"])
        self.assertEqual(len(frame["updates"]), 2)
        for update in frame["updates"]:
            self.assertEqual(update["kind"], 2)  # OOA_OAMD_NATIVE
            self.assertIsNone(update.get("first"))
            self.assertIsNone(update.get("last"))
            self.assertIsNotNone(update["native"]["position"])
            self.assertIsNone(update["effective"])
        motion_path = self.work / "motion.json"
        subprocess.run([fixture, "motion", motion_path], check=True)
        portable = json.loads(motion_path.read_text())
        update, = portable["updates"]
        self.assertEqual(update["kind"], 0)  # OOA_PHYSICAL_LINEAR
        self.assertEqual(update["first"], {"position": [-1, 1, 0], "gain": 0.25})
        self.assertEqual(update["last"], {"position": [1, 1, 0], "gain": 0.75})
        self.assertNotIn("native", update)

    def test_matroska_millisecond_timestamps(self):
        path = self.work / "blocks.mka"
        payload = self.raw.read_bytes()
        half = len(payload) // 2
        path.write_bytes(matroska([(0, payload[:half], 0), (32, payload[half:], 0)]))
        wav = self.work / "blocks.wav"
        self.run_cli("decode", path, "--base", "-o", wav)
        self.assert_wave(wav, 1, 3072)
        rows = self.rows(wav)
        packets = [r for r in rows if r["type"] == "packet"]
        self.assertEqual([r["pts"] for r in packets], [{"ticks": ticks, "num": 1, "den": 1000}
                                                      for ticks in [125, 157]])
        self.assertTrue(all(not r["source_offset_is_file"] and r["file_position"] > 0 for r in packets))
        self.assertEqual([r["elementary_offset"] for r in packets], [0, self.raw.stat().st_size//2])

    def test_matroska_short_packets_and_padding(self):
        subprocess.run([fixture, "short", self.raw], check=True)
        payload = self.raw.read_bytes()
        groups = []
        pos = 0
        for size in [274, 420, 566] * 2:
            groups.append(payload[pos:pos + size])
            pos += size
        self.assertEqual(pos, len(payload))
        # The third packet starts 7 ms after the expected continuous time.
        ticks = [0, 5, 23, 39, 44, 55]
        path = self.work / "short.mka"
        reference = self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        source = wav_payload(reference)
        for padding in ([0] * 6, [0, -1000000, 0, 0, 0, 2000000]):
            path.write_bytes(matroska(zip(ticks, groups, padding)))
            wav = self.work / "short.wav"
            self.run_cli("decode", path, "--base", "-o", wav, "--overwrite")
            rows = self.rows(wav)
            frames = [r for r in rows if r["type"] == "frame"]
            self.assertEqual([r["au"] for r in frames], [0, 0, 0, 1, 1, 1])
            self.assertEqual([r["source_byte"] for r in frames], [0, 274, 694, 1260, 1534, 1954])
            times = [{"ticks": 125+t, "num": 1, "den": 1000} for t in ticks]
            self.assertEqual([r["pts"] for r in frames], times)
            self.assertEqual([r["source_pts"] for r in frames], times)
            if any(padding):
                self.assertEqual(wav_payload(wav), source[:256*4] + source[304*4:(3072-96)*4])
                self.assertEqual(frames[1]["written"], [{"source_sample": 304, "output_sample": 256, "samples": 464}])
            else:
                self.assertEqual(wav_payload(wav), source)

    def test_multi_au_wave_packets(self):
        src = self.work / "core.ac3"
        subprocess.run([fixture, "ac3", src], check=True)
        payload = src.read_bytes()
        fmt = struct.pack("<HHIIHHH", 0x2000, 1, 48000, 4000, 3840, 16, 0)
        wrapped = self.work / "multi.wav"
        wrapped.write_bytes(compressed_wave(fmt, 6144, payload))
        a, b = self.work / "a.wav", self.work / "b.wav"
        for path, out in ((src, a), (wrapped, b)):
            self.run_cli("decode", path, "--base", "-o", out)
        self.assertEqual(wav_payload(a), wav_payload(b))
        rows = self.rows(b)
        packet, = (r for r in rows if r["type"] == "packet")
        self.assertEqual(packet["sample_count"], 6144)
        self.assertTrue(packet["file_position_is_payload"])
        self.assertEqual(wrapped.read_bytes()[packet["file_position"]:], payload)
        frames = [r for r in rows if r["type"] == "frame"]
        self.assertEqual([r["start_sample"] for r in frames], list(range(0, 6144, 1536)))
        self.assertEqual([r["source_byte"] for r in frames], list(range(0, len(payload), 128)))
        self.assertEqual(frames[-1]["written"][0]["source_sample"] + 1536, 6144)

    def test_wave_ends_packet_inside_syncframe(self):
        subprocess.run([fixture, "short", self.raw], check=True)
        payload = self.raw.read_bytes() * 3
        self.raw.write_bytes(payload)
        # WAVEFORMATEXTENSIBLE with the Dolby Digital Plus media subtype.
        fmt = struct.pack("<HHIIHHHHI", 0xfffe, 1, 48000, 39375, 2, 16, 22, 16, 4)
        fmt += bytes.fromhex("af87fba7022dfb42a4d405cd93843bdd")
        path = self.work / "fragments.wav"
        path.write_bytes(compressed_wave(fmt, 9216, payload))
        a, b = self.work / "a.wav", self.work / "b.wav"
        for inp, out in ((self.raw, a), (path, b)):
            self.run_cli("decode", inp, "--base", "-o", out)
        self.assertEqual(wav_payload(a), wav_payload(b))
        rows = self.rows(b)
        frames = [r for r in rows if r["type"] == "frame"]
        packets = [r for r in rows if r["type"] == "packet"]
        starts = {r["source_byte"] for r in frames}
        self.assertTrue(any(p["elementary_offset"] not in starts for p in packets))
        for packet in packets:
            pos, size = packet["elementary_offset"], packet["bytes"]
            owners = [r for r in frames if pos <= r["source_byte"] < pos + size]
            self.assertEqual(packet["sample_count"], sum(r["sample_count"] for r in owners))
            self.assertEqual(packet["start_sample"], owners[0]["start_sample"])
            file_pos = packet["file_position"]
            self.assertEqual(path.read_bytes()[file_pos:file_pos+size], payload[pos:pos+size])

    def test_timestamped_packet_spans_aus(self):
        subprocess.run([fixture, "short", self.raw], check=True)
        payload = self.raw.read_bytes()
        path = self.work / "large-block.mka"
        path.write_bytes(matroska([(0, payload, 0)]))
        rows = [json.loads(line) for line in self.run_cli("inspect", path).stdout.splitlines()]
        packet, = (r for r in rows if r["type"] == "packet")
        self.assertEqual((packet["start_sample"], packet["sample_count"]), (0, 3072))
        frames = [r for r in rows if r["type"] == "frame"]
        self.assertEqual([r["au"] for r in frames], [0, 0, 0, 1, 1, 1])
        for frame in frames:
            time = frame["pts"]
            self.assertEqual(Fraction(time["ticks"] * time["num"], time["den"]),
                             Fraction(125, 1000) + Fraction(frame["start_sample"], 48000))

    def test_configuration_change_starts_new_wave(self):
        core = self.work / "first.ac3"
        subprocess.run([fixture, "ac3", core], check=True)
        self.raw.write_bytes(core.read_bytes() + self.raw.read_bytes())
        wav = self.work / "changed.wav"
        self.run_cli("decode", self.raw, "--base", "-o", wav)
        rows = self.rows(wav)
        segs = [r for r in rows if r["type"] == "segment"]
        self.assertEqual(len(segs), 2)
        self.assert_wave(self.work / segs[0]["file"], 1, 6144)
        self.assert_wave(self.work / segs[1]["file"], 1, 3072)
        self.assertNotEqual(segs[0]["config"], segs[1]["config"])
        configurations = {(r["id"], r["epoch"]) for r in rows if r["type"] == "configuration"}
        frames = {(r["config"], r["epoch"]) for r in rows if r["type"] == "frame"}
        self.assertEqual(configurations, frames)
        self.assertEqual(len({epoch for _, epoch in configurations}), 2)

    def test_wave_channel_order_round_trip(self):
        for channels in [2, 6, 8, 10]:
            path = self.work / f"signed-{channels}.wav"
            subprocess.run([fixture, f"signed-{channels}", path], check=True)
            mask = self.assert_wave(path, channels, 11)
            expected = [(1 if channel % 2 == 0 else -1) * (32 * channel + sample)
                        for sample in range(1, 12) for channel in range(channels)]
            self.assertEqual(wav_payload(path), struct.pack("<" + "f" * len(expected), *expected))
            self.assertEqual(mask, 0x60f if channels == 6 else 0)

    def test_failure_does_not_publish(self):
        output = self.work / "refused.wav"
        self.run_cli("decode", self.raw, "--scene", "-o", output, ok=False)
        self.assertFalse(output.exists())
        self.assertFalse(Path(str(output) + ".jsonl").exists())
        self.raw.write_bytes(self.raw.read_bytes()[:-1])
        error = self.run_cli("decode", self.raw, "--base", "-o", output, ok=False)
        rows = [json.loads(l) for l in error.stderr.splitlines() if l.startswith(b"{")]
        self.assertEqual(rows[-1]["status"], -7)
        self.assertFalse(output.exists())
        self.raw.write_bytes(b"unsupported media")
        self.run_cli("inspect", self.raw, ok=False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--fixture", type=Path, required=True)
    args = parser.parse_args()
    cli, fixture = args.cli, args.fixture
    unittest.main(argv=[__file__])
