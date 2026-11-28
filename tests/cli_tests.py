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
    ftyp = box("ftyp", b"isom" + words(0) + b"isomiso6")
    matrix = words(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    mvhd = full("mvhd", words(0, 0, 48000, extent, 65536) + b"\x01\x00" + bytes(10)
                + matrix + bytes(24) + words(2))
    tkhd = box("tkhd", words(7, 0, 0, 1, 0, extent) + bytes(12) + b"\x01\x00\x00\x00" + matrix + bytes(8))
    elst = full("elst", words(1, extent, skip, 65536))
    mdhd = full("mdhd", words(0, 0, 48000, 3072, 0))
    hdlr = full("hdlr", words(0) + b"soun" + bytes(12) + b"audio\0")
    entry = bytes(6) + b"\x00\x01" + bytes(8) + struct.pack(">HHII", 1, 16, 0, 48000 << 16)
    stsd = full("stsd", words(1) + box("ec-3", entry + box("dec3", bytes.fromhex("0180200200"))))
    stts = full("stts", words(1, 2, 1536))
    stsc = full("stsc", words(1, 1, 2, 1))
    stsz = full("stsz", words(len(payload)//2, 2))
    def movie(first_chunk):
        stco = full("stco", words(1, first_chunk))
        stbl = box("stbl", stsd + stts + stsc + stsz + stco)
        dref = full("dref", words(1) + box("url ", words(1)))
        minf = box("minf", full("smhd", words(0)) + box("dinf", dref) + stbl)
        trak = box("trak", tkhd + box("edts", elst) + box("mdia", mdhd + hdlr + minf))
        return box("moov", mvhd + trak)

    if faststart:
        return ftyp + movie(len(ftyp) + len(movie(0)) + 8) + box("mdat", payload)
    return ftyp + box("mdat", payload) + movie(len(ftyp) + 8)


def ebml(tag, data):
    width = next(n for n in range(1, 9) if len(data) < (1 << (7 * n)) - 1)
    return bytes.fromhex(tag) + ((1 << (7 * width)) | len(data)).to_bytes(width, "big") + data


def matroska(blocks):
    header = ebml("1a45dfa3", ebml("4282", b"matroska") + ebml("4287", bytes([4])) + ebml("4285", bytes([2])))
    info = ebml("1549a966", ebml("2ad7b1", bytes.fromhex("0f4240")) + ebml("4d80", b"OOA") + ebml("5741", b"OOA"))
    audio = ebml("e1", ebml("b5", struct.pack(">d", 48000)) + ebml("9f", bytes([1])))
    track = ebml("ae", ebml("d7", bytes([1])) + ebml("73c5", bytes([1])) + ebml("83", bytes([2]))
                 + ebml("86", b"A_EAC3") + audio)
    cluster = ebml("e7", bytes([125]))
    for ms, block, padding_ns in blocks:
        data = bytes([0x81]) + struct.pack(">hB", ms, 0) + block
        if padding_ns:
            cluster += ebml("a0", ebml("a1", data) + ebml("75a2", padding_ns.to_bytes(8, "big", signed=True)))
        else:
            cluster += ebml("a3", data)
    return header + ebml("18538067", info + ebml("1654ae6b", track) + ebml("1f43b675", cluster))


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
