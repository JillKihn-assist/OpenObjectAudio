# SPDX-License-Identifier: Apache-2.0
"""Standalone ExSS/XLL on coded and edited clocks, including stream-ID changes."""
from array import array
from dataclasses import replace
from itertools import accumulate
import json
from pathlib import Path
from struct import pack, unpack_from
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track


OPTION = "--dts-native-xll"


def standalone(path, channels, rate=48000, *, layout=None):
    # TS 102 114 Table 7-2. Short headers give the size of each physical
    # AU, including the ones carrying only a fragment of an XLL frame.
    data = path.read_bytes()
    units = []
    while data:
        size = ((int.from_bytes(data[6:9], "big") >> 5) & 0xffff) + 1
        units.append(data[:size])
        data = data[size:]
    # Table E-2, construction 17. Both rates span 960 media ticks at 90 kHz.
    flags = (rate == 96000) << 30 | 17 << 25 | 31 << 18
    if layout is None:
        layout = {2: 2, 6: 0x0f, 8: 0x84b}[channels]
    ddts = pack(">IIIBIHB", rate, 0, 0, 24, flags, layout, 0)
    return Track(tuple(units), 960, rate, ddts, clock=90000, fourcc=b"dtsl", waveforms=channels)


class StandaloneXll(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.work = Path(tmp.name)
        subprocess.run([fixture, cls.work], check=True)
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))
        cls.switch = standalone(cls.work / "xll-switch.dts", 8)
        cls.delay = standalone(cls.work / "xll-delay.dts", 6)
        cls.high = standalone(cls.work / "xll-96.dts", 2, 96000)
        cls.parallel = standalone(cls.work / "xll-parallel.dts", 6)

    def invoke(self, *args):
        result = subprocess.run([cli, *args], text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, (args, result.stderr))
        return rows(result.stdout)

    def render(self, path, stream, target, rate, channels, *options):
        wave = self.work / "out.wav"
        self.invoke("render", path, OPTION, "--stream", str(stream), "--target", target,
                    "-o", wave, "--overwrite", *options)
        data = wave.read_bytes()
        self.assertEqual(unpack_from("<HI", data, data.index(b"fmt ") + 10), (channels, rate))
        return wav_payload(wave)

    def check_source(self, path, track, reference, windows, *, offsets=None, stream=0,
                     muted=(), faded=(), binaural=False):
        rate, channels = track.rate, track.waveforms
        count = track.ticks * rate // track.clock
        if path.suffix != ".dts":
            entry = self.invoke("tracks", path)[stream]
            self.assertTrue(entry["codec_supported"], entry)
            self.assertEqual((entry["stream"], entry["sample_rate"], entry["channels"]), (stream, rate, channels))
            self.assertEqual(entry["dts_profile_option"], OPTION)
            self.assertEqual(entry["probe"], "first_lossless_access_unit" if 0 in muted else "first_access_unit")
        head, *report = self.invoke("inspect", path, OPTION, "--stream", str(stream))
        self.assertEqual((head["codec"], head["stream"], head["sample_rate"]), ("dts_native_xll_v1", stream, rate))
        frames = [r for r in report if r["type"] == "frame"]
        sizes = list(map(len, track.samples))
        if offsets is None:
            offsets = list(accumulate(sizes, initial=0))[:-1]
        self.assertEqual([(r["source_byte"], r["access_unit_bytes"]) for r in frames], list(zip(offsets, sizes)))
        # Eight-channel beds can carry different signals even during muted AUs.
        groups = unpack_from(">H", track.udts, 17)[0]
        target, signals = {2: ("2.0", [1, 2]), 0xf: ("5.1", [1, 2, 3, 4, 5, 6]),
                           0x2f: ("5.1.2-top-front", [1, 2, 3, 4, 5, 6, 11, 12]),
                           0x84b: ("7.1", [1, 2, 3, 4, 7, 8, 9, 10])}[groups]
        for i, r in enumerate(frames):
            self.assertEqual((r["au"], r["start_sample"], r["sample_count"], r["sample_rate"]),
                             (i, i * count, count, rate))
            self.assertEqual((r["xll_muted"], r["xll_fade_in"], r["base_decoded"]),
                             (i in muted, i in faded, i not in muted))
            self.assertEqual((r["dts_profile"], r["compatibility_fallback"], r["scene_bound"]), (5, False, True))
            self.assertEqual(r["signal_ids"], signals)
        if not self.caps["features"]["scene_render"]:
            return
        if binaural:
            target, channels = "binaural", 2
        expected = b"".join(clip(reference, a, b, channels) for a, b in windows)
        full = self.render(path, stream, target, rate, channels)
        self.assertTrue(array("f", full) == array("f", expected), "render differs from edited XLL samples")
        if not self.caps["dts_native_xll_seek"]:
            return
        # Read out of order, then repeat across the first fade or initial
        # delay. The last fade depends on a split header two AUs earlier.
        length = len(full) // (channels * 4)
        first = (faded[0] if faded else 1) * count - windows[0][0]
        calls = [(length - 19, 19), (first - 3, 71), (0, 31)]
        if len(windows) > 1:
            calls.append((windows[0][1] - windows[0][0] - 5, 38))
        if faded:
            last = length - (windows[-1][1] - faded[-1] * count)
            calls.extend([(last + 129, 170), (last - 7, 97)])
        calls.append(calls[1])
        schedule = self.work / "cuts.txt"
        schedule.write_text("".join(f"{a} {n}\n" for a, n in calls), encoding="ascii")
        actual = self.render(path, stream, target, rate, channels, "--ranges", schedule, "--interval", str(count))
        self.assertEqual(actual, b"".join(clip(full, a, a + n, channels) for a, n in calls))
        report = rows((self.work / "out.wav.jsonl").read_text(encoding="utf-8"))
        requests = [row for row in report if row["type"] == "range"]
        self.assertEqual([(r["start"], r["count"]) for r in requests], calls)
        self.assertGreater(requests[0]["checkpoint_frame"], 0)
        self.assertEqual([r["decoder_preroll_frames"] for r in requests], [0] * len(calls))

    def decoded(self, name):
        source = self.work / f"xll-{name}.dts"
        output = source.with_suffix(".f32le")
        subprocess.run([streams, "decode", "dts-xll", source, output], check=True, capture_output=True)
        pcm = output.read_bytes()
        output.unlink()
        self.assertTrue(any(pcm))
        return pcm

    def test_initial_delay_high_rate_and_parallel_mix(self):
        self.assertTrue(self.caps["dts_native_xll"])
        self.assertTrue(self.caps["dts_native_xll_clone"])
        if self.caps["features"]["scene_render"]:
            self.assertTrue(self.caps["dts_native_xll_seek"])
        for name, track, muted in (("delay", self.delay, (0,)), ("96", self.high, ()),
                                   ("parallel", self.parallel, ())):
            with self.subTest(source=name):
                pcm = self.decoded(name)
                factor = track.rate // 48000
                whole = [(0, 1536 * factor)]
                self.check_source(self.work / f"xll-{name}.dts", track, pcm, whole, muted=muted)
                path = self.work / "laced.mkv"
                path.write_bytes(matroska_tracks([mkv_entry(track.waveforms, track.rate)],
                                                 [(1, 0, track.samples, -2_000_000, "ebml", 32)]))
                self.check_source(path, track, pcm, [(96 * factor, 1536 * factor)], muted=muted)
                data, positions = movie(pcm_track(), track, fragmented=True, fragment_size=1)
                path = self.work / "delay.mp4"
                path.write_bytes(data)
                self.check_source(path, track, pcm, whole, stream=1, offsets=positions[1], muted=muted)

    def test_top_front_bed(self):
        source = self.work / "xll-top-front.dts"
        track = standalone(source, 8, layout=0x2f)
        expected = pack("<12288f", *((-1 if i % 2 else 1) * (1301 * c + 10000 * au + i) / 2**23
                                    for au in range(3) for i in range(512) for c in (2, 3, 1, 6, 4, 5, 7, 8)))
        self.assertTrue(self.decoded("top-front") == expected)
        self.check_source(source, track, expected, [(0, 1536)])
        mkv = self.work / "top-front.mkv"
        mkv.write_bytes(matroska_tracks([mkv_entry(8, 48000)], [(1, 0, track.samples, 0, "ebml", 32)]))
        self.check_source(mkv, track, expected, [(0, 1536)])
        implicit = standalone(self.work / "xll-top-front-implicit.dts", 8, layout=0x2f)
        for candidate in (track, implicit):
            for fragmented in (False, True):
                with self.subTest(fragmented=fragmented, implicit=candidate is implicit):
                    data, positions = movie(pcm_track(), candidate, fragmented=fragmented, fragment_size=1)
                    path = self.work / "top-front.mp4"
                    path.write_bytes(data)
                    self.check_source(path, candidate, expected, [(0, 1536)], offsets=positions[1], stream=1)

    def test_switch_edits_and_seek(self):
        changes = dict(muted=(1, 4, 5), faded=(2, 6))
        source = self.work / "xll-switch.dts"
        pcm = self.decoded("switch")
        self.check_source(source, self.switch, pcm, [(0, 4096)], **changes)
        # Trim at two Block boundaries, including one cut through the
        # delayed replacement's header. All AUs still advance decoding.
        path = self.work / "switched.mkv"
        packets = self.switch.samples
        path.write_bytes(matroska_tracks([mkv_entry(8)],
                                         [(1, 0, packets[:4], 4_000_000, "xiph", 43),
                                          (1, 43, packets[4:], -13_000_000, "ebml", 42)]))
        self.check_source(path, self.switch, pcm, [(0, 1856), (2672, 4096)], **changes)
        # Edit starts use 90 kHz media ticks. Durations use 48 kHz movie ticks.
        edited = replace(self.switch, edits=((121, 1536), (4111, 1829)))
        windows = [(65, 1601), (2193, 4022)]
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, positions = movie(pcm_track(), edited, movie_clock=48000, fragmented=fragmented, fragment_size=2)
                path = self.work / "switched.mp4"
                path.write_bytes(data)
                self.check_source(path, edited, pcm, windows, offsets=positions[1], stream=1, **changes)
                if fragmented and self.caps["dts_native_xll_binaural_seek"]:
                    ears = self.render(source, 0, "binaural", 48000, 2)
                    self.check_source(path, edited, ears, windows, offsets=positions[1], stream=1,
                                      binaural=True, **changes)

    def reject(self, path):
        args = [path, OPTION]
        actions = [("inspect", *args, "-o", self.work / "rejected.jsonl")]
        if self.caps["features"]["scene_render"]:
            render = ("render", *args, "--target", "5.1")
            actions.append((*render, "-o", self.work / "rejected.wav"))
            if self.caps["dts_native_xll_seek"]:
                schedule = self.work / "first.txt"
                schedule.write_text("0 13\n", encoding="ascii")
                actions.append((*render, "--ranges", schedule, "-o", self.work / "range.wav"))
        for action in actions:
            before = set(self.work.iterdir())
            result = subprocess.run([cli, *action], capture_output=True)
            self.assertEqual(result.returncode, 1, (action, result.stderr))
            self.assertEqual(set(self.work.iterdir()), before)

    def test_requires_a_playable_standalone_asset(self):
        for name in ("xll-residual.dts", "d4-history.dts"):
            self.reject(self.work / name)
        prefix = replace(self.delay, samples=self.delay.samples[:1])
        raw = self.work / "waiting.dts"
        raw.write_bytes(prefix.samples[0])
        self.reject(raw)
        path = self.work / "waiting.mp4"
        path.write_bytes(movie(prefix)[0])
        row, = self.invoke("tracks", path)
        self.assertFalse(row["codec_supported"], row)
        self.assertNotIn("dts_profile_option", row)
        self.reject(path)

    def test_clock_and_sample_entry_must_describe_xll(self):
        path = self.work / "invalid.mp4"
        data, _ = movie(self.high)
        path.write_bytes(data.replace(b"dtsl", b"dtsh", 1))
        self.reject(path)
        start = data.index(b"ddts")
        for name, pos, mask in (("missing", start, 1), ("duration", start + 17, 0x40),
                                ("construction", start + 17, 2), ("multi", start + 23, 0x80),
                                ("LBR duration", start + 23, 0x40)):
            with self.subTest(field=name):
                invalid = data.copy()
                invalid[pos] ^= mask
                path.write_bytes(invalid)
                row, = self.invoke("tracks", path)
                self.assertFalse(row["codec_supported"], row)
                self.reject(path)
        # The sample entry says 7.1 but the audio carries 5.1.2. Both
        # have eight channels and the same clock.
        for name in ("xll-top-front.dts", "xll-top-front-implicit.dts"):
            mismatched = standalone(self.work / name, 8, layout=0x84b)
            for fragmented in (False, True):
                with self.subTest(source=name, fragmented=fragmented):
                    path.write_bytes(movie(mismatched, fragmented=fragmented, fragment_size=1)[0])
                    row, = self.invoke("tracks", path)
                    self.assertFalse(row["codec_supported"], row)
                    self.reject(path)
        wrong = self.work / "rate.mkv"
        wrong.write_bytes(matroska_tracks([mkv_entry(2, 48000)], [(1, 0, self.high.samples, 0, "fixed", 32)]))
        self.reject(wrong)


if __name__ == "__main__":
    cli, streams, fixture = sys.argv[1:4]
    unittest.main(argv=[sys.argv[0], *sys.argv[4:]])
