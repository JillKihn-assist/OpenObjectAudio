# SPDX-License-Identifier: Apache-2.0
"""DTS-HD HRA XXCH carriers on coded and edited MP4 and Matroska timelines."""
import json
from pathlib import Path
from struct import iter_unpack, pack, pack_into, unpack_from
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_hd_container_cli import dts_track
from dts_hd_mp4_cli import hd, movie
from dts_mp4_cli import clip, rows


OPTION = "--dts-native-hra"
HRA = ["FL", "FR", "FC", "LFE", "Lss", "Rss", "Lsr", "Rsr"]
CORE = ["FL", "FR", "FC", "LFE", "Ls", "Rs"]
STRIDE = len(HRA) * 4  # Interleaved float32.
# Movie and media clocks in ticks of 1/48000 s, including for X96 tracks.
EDITS = ((128, 576), (1080, 408))


def rate(code):
    return 96000 if code in (12, 13) else 48000


def hra_movie(paths, fragmented):
    # The shared dtsh writer supplies 7.1 and 24 bits. Set the actual
    # Core size, StreamConstruction and decoded AU clock (TS 102 114 E.2).
    tracks = [hd(path, edits=EDITS) for path in paths.values()]
    data, _ = movie(*tracks, movie_clock=48000, fragmented=fragmented, fragment_size=2)
    cursor = data.index(b"moov")
    for code, track in zip(paths, tracks):
        cursor = data.index(b"ddts", cursor) + 4
        core_bytes = ((int.from_bytes(track.samples[0][5:8], "big") >> 4) & 0x3fff) + 1
        duration = 1 if rate(code) == 96000 else 0
        flags = duration << 30 | code << 25 | 1 << 24 | 9 << 18 | core_bytes << 4
        pack_into(">I", data, cursor, rate(code))
        pack_into(">I", data, cursor + 13, flags)
    return data


def hra_matroska(paths):
    headers = [dts_track().replace(pack(">d", 48000), pack(">d", rate(code))) for code in paths]
    # Each block spans 32 ms. Trim 12 ms across two laces, once per block.
    blocks = [(i, 0, hd(path).samples, pad, "ebml", 32)
              for i, (path, pad) in enumerate(zip(paths.values(), (12_000_000, -12_000_000)), 1)]
    return matroska_tracks(headers, blocks)


class HraContainers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.work = Path(tmp.name)
        subprocess.run([fixture, cls.work], check=True)

    def invoke(self, *args):
        result = subprocess.run(args, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def decode(self, mode, path, *options):
        dst = path.with_suffix(".f32le")
        report = json.loads(self.invoke(streams, "decode", mode, path, dst, *options))
        pcm = dst.read_bytes()
        dst.unlink()
        return report, pcm

    def inspect(self, path, hz, *options):
        report = rows(self.invoke(cli, "inspect", path, OPTION, *options))
        frames = [r for r in report if r["type"] == "frame"]
        block = 512 * (hz // 48000)
        self.assertEqual([(f["start_sample"], f["sample_count"], f["sample_rate"]) for f in frames],
                         [(i * block, block, hz) for i in range(3)])
        for frame in frames:
            self.assertEqual(len(frame["signal_ids"]), len(HRA))
            self.assertFalse(frame["compatibility_fallback"])
        return [(f["dts_profile"], f["access_unit_bytes"], f["elements"]) for f in frames]

    def render(self, path, hz, *options):
        wav = path.with_suffix(".wav")
        self.invoke(cli, "render", path, OPTION, "--target", "7.1", *options, "--overwrite", "-o", wav)
        content = wav.read_bytes()
        self.assertEqual(unpack_from("<HI", content, content.index(b"fmt ") + 10), (8, hz))
        return wav_payload(wav)

    def check_ranges(self, src, hz, select, expected, boundary):
        # Backwards seek, cross a cut or AU boundary, then replay the same span.
        cuts = [(len(expected) // STRIDE - 1, 1), (boundary - 3, 12), (0, 15), (boundary - 3, 12)]
        schedule = src.with_suffix(".tsv")
        schedule.write_text("".join(f"{start} {count}\n" for start, count in cuts), encoding="ascii")
        pcm = self.render(src, hz, *select, "--ranges", schedule, "--interval", str(512 * (hz // 48000)))
        self.assertEqual(pcm, b"".join(clip(expected, a, a + n) for a, n in cuts))

    def test_carriers(self):
        # Each construction in Table E-2 occurs once. Pair an embedded XXCH
        # with an external one and include both AU clocks in the last two files.
        for name, codes, seek in (("ordinary.mp4", (3, 9), 3), ("fragmented.mp4", (5, 12), 12),
                                  ("laced.mkv", (8, 13), 13)):
            source = self.work / name
            paths = {c: self.work / f"xxch-{c}.dts" for c in codes}
            mkv = source.suffix == ".mkv"
            source.write_bytes(hra_matroska(paths) if mkv else hra_movie(paths, name == "fragmented.mp4"))
            catalogue = rows(self.invoke(cli, "tracks", source))
            self.assertEqual(len(catalogue), len(paths))
            for i, (code, raw) in enumerate(paths.items()):
                with self.subTest(container=name, construction=code):
                    hz = rate(code)
                    factor = hz // 48000
                    row = catalogue[i]
                    self.assertEqual((row["stream"], row["channels"], row["sample_rate"]), (i, 8, hz))
                    self.assertTrue(row["codec_supported"])
                    self.assertEqual(row["dts_profile_option"], OPTION)
                    for mode, clock, speakers in (("dts-hra", hz, HRA), ("dts-core", 48000, CORE)):
                        info, pcm = self.decode(mode, raw)
                        self.assertEqual((info["sample_rate"], info["speakers"]), (clock, speakers))
                        self.assertEqual((info["access_units"], info["frames"]), (3, clock * 32 // 1000))
                        packed, coded = self.decode(mode, source, "--coded-stream", str(i))
                        self.assertEqual(packed, info)
                        self.assertTrue(coded == pcm, f"{mode} PCM differs from the elementary stream")

                    select = ("--stream", str(i))
                    self.assertEqual(self.inspect(source, hz, *select), self.inspect(raw, hz))
                    full = self.render(raw, hz)
                    block = 512 * factor
                    self.assertEqual(len(full), 3 * block * STRIDE)
                    self.assertTrue(all(any(ch) for ch in zip(*iter_unpack("<8f", full))))
                    if mkv:
                        trim = 12 * hz // 1000
                        start = 0 if i == 0 else trim
                        expected = clip(full, start, start + 3 * block - trim)
                        boundary = block - start % block
                    else:
                        expected = b"".join(clip(full, a * factor, (a + n) * factor) for a, n in EDITS)
                        boundary = EDITS[0][1] * factor
                    self.assertTrue(self.render(source, hz, *select) == expected, "edited PCM mismatch")
                    if code == seek:
                        self.check_ranges(source, hz, select, expected, boundary)

    def test_stereo_ranges(self):
        caps = json.loads(self.invoke(cli, "capabilities"))
        plans = []
        if caps["scene_adapt_bed"] and caps["dts_native_hra_seek"]:
            plans.append(("2.0", 12, "--adapt-bed"))
        if caps["dts_native_hra_binaural_seek"]:
            plans.append(("binaural", 3))
        for target, code, *options in plans:
            with self.subTest(target=target):
                src = self.work / f"xxch-{code}.dts"
                wave = src.with_suffix(".wav")
                schedule = src.with_suffix(".tsv")
                frames = 1536 * (rate(code) // 48000)
                args = [cli, "render", src, OPTION, "--target", target, *options, "--overwrite", "-o", wave]
                self.invoke(*args)
                full = wav_payload(wave)
                self.assertEqual(len(full), frames * 8)
                self.assertTrue(any(full))
                schedule.write_text(f"{frames - 17} 17\n300 800\n", encoding="ascii")
                self.invoke(*args, "--ranges", schedule, "--interval", "512")
                self.assertEqual(wav_payload(wave), full[-17 * 8:] + clip(full, 300, 1100, channels=2))

    def test_wrong_clock_only_rejects_the_affected_track(self):
        paths = {c: self.work / f"xxch-{c}.dts" for c in (8, 13)}
        for name in ("laced.mkv", "ordinary.mp4", "fragmented.mp4"):
            with self.subTest(container=name):
                # Keep both AUs intact. Change only the X96 track's declared clock.
                source = self.work / name
                if source.suffix == ".mkv":
                    data = hra_matroska(paths).replace(pack(">d", 96000), pack(">d", 48000), 1)
                else:
                    data = hra_movie(paths, name == "fragmented.mp4")
                    second = data.index(b"ddts", data.index(b"ddts") + 4)
                    pack_into(">I", data, second + 4, 48000)
                source.write_bytes(data)
                good, bad = rows(self.invoke(cli, "tracks", source))
                self.assertTrue(good["codec_supported"])
                self.assertEqual(good["channels"], 8)
                self.assertFalse(bad["codec_supported"])
                self.assertEqual(bad["channels"], 8 if source.suffix == ".mkv" else None)
                result = subprocess.run([cli, "inspect", source, OPTION, "--stream", "1"],
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, 1)
                self.assertEqual(bad["diagnostic"]["message"], result.stderr.splitlines()[-1])


if __name__ == "__main__":
    cli, streams, fixture = sys.argv[1:4]
    unittest.main(argv=[sys.argv[0], *sys.argv[4:]])
