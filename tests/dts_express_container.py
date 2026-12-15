# SPDX-License-Identifier: Apache-2.0
"""DTS Express channel beds on standalone, Matroska and edited ISO BMFF clocks."""
from array import array
from dataclasses import replace
import json
from pathlib import Path
from struct import pack, unpack_from
import subprocess
import sys
import tempfile
import unittest

from cli_tests import box, ebml, matroska_tracks, mkv_audio, wav_payload
from dts_express import content, run, subwoofer, tonal, wrap
from dts_express_presentations import multiplex
from fixtures.dts_lbr_downmix import stereo_pairs
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, mp4, pcm_track


OPTION = "--dts-native-express"


def express(rate=48000, *, channels=2, flags=0x14, edits=()):
    code = {8000: 0, 12000: 10, 16000: 1, 22050: 5, 24000: 11, 32000: 2, 44100: 6, 48000: 12}[rate]
    groups = 15 if channels == 6 else 2
    extended = flags in (0x04, 0x0c)
    body = subwoofer(96 if extended else 64) + tonal(5) if channels == 6 else tonal(2)
    # Only the first AU carries ExSS static fields and LBR initialization.
    samples = tuple(wrap(body, groups=groups, sample_code=code, flags=flags, static=i == 0,
                         init=2 if i == 0 else i % 2) for i in range(6))
    # TS 102 114 Table E-2, construction 18. LBRDurationMod expands
    # the nominal sample count independently of the track timescale.
    duration = 1 if rate < 16000 else 2 if rate < 32000 else 3
    count = (512 << duration) * (3 if extended else 2) // 2
    ddts = pack(">IIIBIHB", rate, 0, 0, 24, duration << 30 | 18 << 25 | 31 << 18,
                groups, 0x40 if extended else 0)
    return Track(samples, count, rate, ddts, rate, edits, fourcc=b"dtse", waveforms=channels)


def movie(*tracks, **kwargs):
    # Reuse the sample tables and replace the descriptor slot in place.
    data, offsets = mp4(*tracks, sync=False, **kwargs)
    for track in tracks:
        if not track.udts:
            continue
        base = 44100 if track.rate in (22050, 44100) else 32000 if track.rate in (16000, 32000) else 48000
        entry = box("dtse", pack(">6xH8xHH4xI", 1, track.waveforms, 16, base << 16) + box("ddts", track.udts))
        start = data.index(box("udts", track.udts)) - 36
        data[start:start+len(entry)] = entry
    return data, offsets


class ExpressContainers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.work = Path(tmp.name)
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))

    def invoke(self, *args):
        out = subprocess.run(args, capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, (args, out.stderr))
        return rows(out.stdout)

    def inspect(self, path, track, stream, offsets):
        report = self.invoke(cli, "inspect", path, OPTION, "--stream", str(stream))
        self.assertEqual((report[0]["stream"], report[0]["sample_rate"]), (stream, track.rate))
        self.assertEqual(report[0]["codec"], "dts_native_express_v1")
        frames = [row for row in report if row["type"] == "frame"]
        self.assertEqual([r["source_byte"] for r in frames], offsets)
        count = track.ticks * track.rate // track.clock
        for i, row in enumerate(frames):
            self.assertEqual((row["start_sample"], row["sample_count"]), (i * count, count))
            self.assertEqual((row["dts_profile"], row["compatibility_fallback"]), (8, False))
            self.assertEqual(row["signal_ids"], list(range(1, track.waveforms + 1)))

    def render(self, path, target, rate, channels, *options):
        wave = self.work / "out.wav"
        self.invoke(cli, "render", path, OPTION, "--target", target, *options, "-o", wave, "--overwrite")
        data = wave.read_bytes()
        self.assertEqual(unpack_from("<HI", data, data.index(b"fmt ") + 10), (channels, rate))
        return wav_payload(wave)

    def compare(self, path, track, stream, windows, binaural=False):
        raw = self.work / "source.dts"
        raw.write_bytes(b"".join(track.samples))
        channels = 2 if binaural else track.waveforms
        target = "binaural" if binaural else "5.1" if channels == 6 else "2.0"
        if binaural:
            full = self.render(raw, target, track.rate, channels)
        else:
            dest = self.work / "source.f32"
            self.invoke(streams, "decode", "dts-express", raw, dest)
            full = dest.read_bytes()
            dest.unlink()
        self.assertTrue(any(array("f", full)))
        self.assertEqual(len(full), len(track.samples) * track.ticks * track.rate // track.clock * 4 * channels)
        expected = b"".join(clip(full, a, b, channels) for a, b in windows)
        selected = ("--stream", str(stream))
        rendered = self.render(path, target, track.rate, channels, *selected)
        # An identity speaker mix can turn -0 into +0. Check every float,
        # then use the exact rendered bytes for random access.
        self.assertTrue(array("f", rendered) == array("f", expected),
                        "rendered PCM differs from the edited elementary stream")

        # Read backward across a cut twice, with a final partial AU.
        boundary = windows[0][1] - windows[0][0]
        cuts = [(len(expected) // (4 * channels) - 9, 9), (boundary - 20, 48), (0, 257), (boundary - 20, 48)]
        schedule = self.work / "slices.txt"
        schedule.write_text("".join(f"{start} {n}\n" for start, n in cuts), encoding="ascii")
        slices = self.render(path, target, track.rate, channels, *selected,
                             "--ranges", schedule, "--interval", "1024")
        self.assertEqual(slices, b"".join(clip(rendered, a, a + n, channels) for a, n in cuts))

    def test_elementary_clocks(self):
        path = self.work / "stereo.dts"
        for rate in (8000, 12000, 16000, 22050, 24000, 32000, 44100, 48000):
            with self.subTest(rate=rate):
                track = express(rate)
                path.write_bytes(b"".join(track.samples))
                self.inspect(path, track, 0, [i * len(track.samples[0]) for i in range(len(track.samples))])
                if self.caps["features"]["scene_render"]:
                    self.compare(path, track, 0, [(0, track.ticks), (track.ticks, len(track.samples) * track.ticks)])

    def test_mp4_tracks_and_ranges(self):
        # Both use a 48 kHz movie clock. Only the second uses a 90 kHz media clock.
        full = express(channels=6, edits=((192, 7200), (9000, 14000)))
        longer = replace(express(flags=0x04), ticks=11520, clock=90000, edits=((600, 11700), (36000, 12500)))
        for fragmented in (False, True):
            data, positions = movie(pcm_track(), full, longer, movie_clock=48000, fragmented=fragmented, fragment_size=2)
            path = self.work / "multiple.mp4"
            path.write_bytes(data)
            catalog = self.invoke(cli, "tracks", path)
            for i, track, windows in ((1, full, [(192, 7392), (9000, 23000)]),
                                      (2, longer, [(320, 12020), (19200, 31700)])):
                with self.subTest(fragmented=fragmented, stream=i):
                    row = catalog[i]
                    self.assertTrue(row["codec_supported"], row)
                    self.assertEqual((row["stream"], row["channels"], row["dts_profile_option"]),
                                     (i, track.waveforms, OPTION))
                    self.inspect(path, track, i, positions[i])
                    if self.caps["features"]["scene_render"]:
                        self.compare(path, track, i, windows)
                    if fragmented and i == 2 and self.caps["dts_native_express_binaural_seek"]:
                        self.compare(path, track, i, windows, binaural=True)

    def test_embedded_stereo_history(self):
        # Seek in an extended 5.1 stream and compare with direct coding
        # of each original channel, including the predictor at each cut.
        track = express(channels=6, flags=0x0c)
        ecs, direct = stereo_pairs(15, 0x0c, wrap, subwoofer(96))

        def units(data):
            return tuple(data[i:i + 4096] for i in range(0, len(data), 4096))

        path = self.work / "embedded.mp4"
        coded = replace(track, samples=units(ecs))
        data, offsets = movie(coded, movie_clock=48000, fragmented=True, fragment_size=2)
        path.write_bytes(data)
        self.inspect(path, coded, 0, offsets[0])
        if self.caps["features"]["scene_render"]:
            reference = replace(track, samples=units(direct))
            self.compare(path, reference, 0, [(0, 6144), (6144, 18432)])

    def test_laced_matroska(self):
        # 24 kHz / 3072 PCM samples per AU. The first lace holds two AUs.
        # Both 130 ms trims cross AU boundaries, once per Block.
        track = express(24000, flags=0x0c)
        a = track.samples
        blocks = [(1, 0, (a[0] + a[1], a[2]), -130000000, "ebml", 384),
                  (1, 384, a[3:], 130000000, "fixed", 384)]
        header = mkv_audio(b"A_DTS", channels=2).replace(ebml("6264", b"\x10"), ebml("6264", b"\x18"))
        header = header.replace(pack(">d", 48000), pack(">d", track.rate))
        path = self.work / "laced.mkv"
        path.write_bytes(matroska_tracks([header], blocks))
        row, = self.invoke(cli, "tracks", path)
        self.assertEqual((row["channels"], row["sample_rate"], row["dts_profile_option"]), (2, 24000, OPTION))
        self.inspect(path, track, 0, [i * len(a[0]) for i in range(6)])
        if self.caps["features"]["scene_render"]:
            self.compare(path, track, 0, [(3120, 9216), (9216, 15312)])

    def test_track_and_presentation_are_independent(self):
        stereo = wrap(tonal(2), groups=2)
        surround = wrap(content())
        track = (stereo, surround)
        frames = (multiplex(track), multiplex(track, order=(0, 1)), multiplex(track))
        path = self.work / "programmes.mkv"
        path.write_bytes(matroska_tracks(
            [mkv_audio(b"A_DTS", channels=1), mkv_audio(b"A_DTS", channels=6)],
            [(1, 0, wrap(tonal(1), groups=1), 0), (2, 0, frames, 0, "fixed", 256)]))
        for index, unit in enumerate((surround, stereo)):
            output = self.work / f"mix{index}.f32"
            report, = self.invoke(streams, "decode", "dts-express", path, output,
                                  "--presentation", str(index), "--coded-stream", "1", "--preroll", "1")
            ref, pcm = run(streams, unit * 3, preroll=1)
            self.assertEqual(report["speakers"], ref["speakers"])
            self.assertEqual(output.read_bytes(), pcm)

    def test_rejects_misdeclared_tracks(self):
        track = express()
        path = self.work / "clocks.mp4"

        def flip(offset, mask):
            ddts = bytearray(track.udts)
            ddts[offset] ^= mask
            return replace(track, udts=bytes(ddts))

        # A valid ExSS directory alone cannot establish decoder support.
        corrupt = bytearray(track.samples[0])
        corrupt[-1] ^= 1
        variants = {
            "initialization": replace(track, samples=track.samples[1:]),
            "checksum": replace(track, samples=(bytes(corrupt), *track.samples[1:])),
            "fragment": replace(track, ticks=512),
            "rate": replace(track, udts=pack(">I", 24000) + track.udts[4:]),
            "duration": flip(13, 0x40),
            "construction": flip(13, 2),
            "lbr_modifier": flip(19, 0x40),
        }
        for fault, bad in variants.items():
            with self.subTest(fault=fault):
                data, _ = movie(track, bad, movie_clock=48000, fragmented=True, fragment_size=2)
                # The valid track has no ddts. Its clock comes from the ExSS.
                first = data.index(b"ddts")
                data[first:first+4] = b"free"
                path.write_bytes(data)
                good, invalid = self.invoke(cli, "tracks", path)
                self.assertTrue(good["codec_supported"], good)
                self.assertFalse(invalid["codec_supported"], invalid)
                self.assertNotIn("dts_profile_option", invalid)
                result = subprocess.run([cli, "inspect", path, OPTION, "--stream", "1"], capture_output=True)
                self.assertEqual(result.returncode, 1)


if __name__ == "__main__":
    cli, streams = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
