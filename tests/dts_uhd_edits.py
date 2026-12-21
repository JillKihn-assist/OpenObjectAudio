# SPDX-License-Identifier: Apache-2.0
"""Replay DTS-UHD movie edits against the continuous elementary-stream PCM."""
from dataclasses import replace
from fractions import Fraction
from math import ceil
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

import dts_ace as ace
from dts_ace_mp4 import pair, track as ace_track
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import mp4, track

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from verify_audio import FloatWave  # noqa: E402


ORIGIN = 2**55 + 3  # Exact media ticks beyond binary64 integer precision.
CHANNELS = {"5.1.2": 8, "2.0": 2, "binaural": 2}


def movie(source, edits, clock, origin=None):
    fragmented = origin is not None
    if fragmented and edits != ((0, 0),):
        edits = tuple((start if start == -1 else origin + start, length) for start, length in edits)
    entry = replace(source, edits=edits, edit_version=int(fragmented))
    data, _ = mp4(entry, movie_clock=clock, fragmented=fragmented, fragment_size=2)
    if fragmented:
        pos = 0
        for first in range(0, len(entry.samples), 2):
            pos = data.index(b"tfdt", pos) + 8
            struct.pack_into(">Q", data, pos, origin + first * entry.ticks)
    return data


def sample_map(source, frames, edits, clock):
    """Each output point maps to a decoded frame, or None for silence."""
    if not edits:
        return list(range(frames))
    scheduled = any(start == -1 for start, _ in edits)
    elapsed = Fraction()
    points = []
    for start, length in edits:
        duration = Fraction(length * source.rate, clock)
        if scheduled:
            # Keep later edits on the movie clock even if a rounded media
            # duration extends a fraction of one tick beyond the final AU.
            points.extend([None] * (ceil(elapsed) - len(points)))
        elapsed += duration
        if start == -1:
            points.extend([None] * (ceil(elapsed) - len(points)))
            continue
        first = Fraction(start * source.rate, source.clock)
        stop = ceil(first + duration)
        if scheduled:
            stop = ceil(first) + ceil(elapsed) - len(points)
        points.extend(range(ceil(first), min(stop, frames) if length else frames))
    return points


class DtsUhdEdits(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([fixture, cls.root], check=True)
        cls.caps, = rows(subprocess.check_output([cli, "capabilities"]))

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.movie = self.work / "edited.mp4"
        self.wave = self.work / "out.wav"
        self.report = self.work / "out.wav.jsonl"
        self.ranges = self.work / "ranges.tsv"

    def sources(self):
        yield "XLL", track(self.root / "smooth.dtsuhd", repeat=4, clock=96000), "5.1.2"
        yield "XLL 2x", track(self.root / "double-rate.dtsuhd", repeat=2), "5.1.2"
        if self.caps.get("dts_native_ace_channel_mask"):
            for profile, rate in ((2, 48000), (3, 44100)):
                units = pair(rate=rate) + (ace.frame(ace.spectral(True, False, 1), True, rate=rate),
                                           ace.frame(ace.spectral(True, True, 1), True, sync=False))
                yield f"ACE {profile}", ace_track(units, 6, 2 * rate, profile=profile, rate=rate), "2.0"

    def invoke(self, *args, reject=False):
        result = subprocess.run([cli, *args], capture_output=True, text=True)
        self.assertEqual(result.returncode, int(reject), (args, result.stderr))
        if not reject:
            return rows(result.stdout)

    def render(self, path, target, source, *args):
        self.invoke("render", path, "--target", target, *args, "--overwrite", "-o", self.wave)
        report = rows(self.report.read_text(encoding="utf-8"))
        channels = CHANNELS[target]
        segment, = (row for row in report if row["type"] == "segment")
        self.assertEqual((segment["rate"], segment["channels"]), (source.rate, channels))
        samples = report[-1]["exported_samples"]
        with FloatWave(self.wave) as wave:
            self.assertEqual((wave.sample_format, wave.sample_rate, wave.channels, wave.frames),
                             ("float32", source.rate, channels, samples))
            self.assertEqual(wave.channel_mask or 0, segment["wave_mask"])
            header_size = wave.file.tell()
            pcm = wave.read(samples)
            wave.file.seek(0)
            header = wave.file.read(header_size)
        # The muxer derives fact from packet timestamps, independently
        # of the data size obtained by seeking to the last edited frame.
        self.assertEqual(struct.unpack_from("<II", header, header.index(b"fact") + 4), (4, samples))
        self.assertEqual(struct.unpack_from("<I", header, 4)[0] + 8, header_size + len(pcm))
        return pcm, report

    def check_ranges(self, source, target, expected, points, lookahead):
        # Start at the end, cross every discontinuity backwards, then
        # replay the whole programme and individual gaps in isolation.
        edges = [0]
        for i, (left, right) in enumerate(zip(points, points[1:]), 1):
            continuation = None if left is None else left + 1
            if right != continuation:
                edges.append(i)
        cuts = [(len(points) - 1, 1)]
        cuts.extend((i - 1, 2) for i in reversed(edges[1:]))
        cuts.append((0, len(points)))
        edges.append(len(points))
        cuts.extend((i, end - i) for i, end in zip(edges, edges[1:]) if points[i] is None)
        self.ranges.write_text("".join(f"{i} {n}\n" for i, n in cuts), encoding="ascii")
        au = source.ticks * source.rate // source.clock
        # ACE delivers its last AU during drain, after the last snapshot.
        last = (len(source.samples) - 1) * au - lookahead
        pcm, report = self.render(self.movie, target, source, "--ranges", self.ranges, "--interval", str(au))
        self.assertEqual(report[0]["edited_samples"], len(points))
        requests = [r for r in report if r["type"] == "range"]
        self.assertEqual([(r["start"], r["count"]) for r in requests], cuts)
        offset = 0
        channels = CHANNELS[target]
        for (start, count), row in zip(cuts, requests):
            subset = points[start:start+count]
            self.assertEqual((row["output_sample"], row["silence_samples"]), (offset, subset.count(None)))
            first = next((p for p in subset if p is not None), None)
            if first is None:
                self.assertEqual((row["checkpoint_frame"], row["bytes_read"], row["preroll_frames"]), (None, 0, 0))
            else:
                self.assertEqual(row["checkpoint_frame"], min(first // au * au, last))
            self.assertTrue(clip(pcm, offset, offset + count, channels) == clip(expected, start, start + count, channels),
                            f"range PCM differs at {start} + {count}")
            offset += count
        self.assertEqual(report[-1]["exported_samples"], offset)

    def check(self, source, target, edits, clock, origin=None):
        raw = self.work / ("audio.dtsx" if source.fourcc == b"dtsx" else "audio.dtsuhd")
        raw.write_bytes(b"".join(source.samples))
        full, sequence = self.render(raw, target, source)
        first = next(r for r in sequence if r["type"] == "frame")
        stride = 4 * CHANNELS[target]
        frames = len(source.samples) * source.ticks * source.rate // source.clock
        self.assertEqual(len(full), frames * stride)
        points = sample_map(source, frames, edits, clock)
        expected = b"".join(bytes(stride) if p is None else full[p*stride:(p+1)*stride] for p in points)
        self.movie.write_bytes(movie(source, edits, clock, origin))
        info, = self.invoke("tracks", self.movie)
        self.assertTrue(info["codec_supported"], info["diagnostic"])
        self.assertEqual(info["edited_samples"], len(points))
        inspected = [r for r in self.invoke("inspect", self.movie) if r["type"] == "frame"]
        self.assertEqual([(r["decode_time"], r["start_sample"]) for r in inspected],
                         [((origin or 0) + i * source.ticks, i * source.ticks * source.rate // source.clock)
                          for i in range(len(source.samples))])
        pcm, report = self.render(self.movie, target, source)
        self.assertTrue(pcm == expected, f"edited PCM differs, {len(pcm)//stride} vs {len(points)} frames")
        end, = (r for r in report if r["type"] == "segment_end")
        self.assertEqual((end["samples"], end.get("silence_samples", 0)), (len(points), points.count(None)))
        written = [None] * len(points)
        mapped = 0
        for row in report:
            for part in row.get("written", ()):
                i, start, count = (part[k] for k in ("output_sample", "source_sample", "samples"))
                written[i:i+count] = range(start, start + count)
                mapped += count
        self.assertEqual(written, points)
        self.assertEqual(mapped, len(points) - points.count(None))
        self.check_ranges(source, target, expected, points, first.get("ace_lookahead_samples", 0))

    def test_repeated_and_overlapping_fractional_intervals(self):
        for name, source, target in self.sources():
            end = len(source.samples) * source.ticks
            late = (end - 2251, 1231)
            # [1.5, 1.99) at 44.1 kHz contains no sample. At 48 kHz
            # the same one-tick edit includes frame 2.
            edits = (late, (1933, 2007), (3, 107), (2017, 997), late, (3, 1),
                     (end - 301, ceil(Fraction(301 * 90000, source.clock))))
            for origin in (None, ORIGIN):
                with self.subTest(codec=name, origin=origin):
                    self.check(source, target, edits, 90000, origin)

    def test_gaps_and_rounded_tail(self):
        for name, source, speakers in self.sources():
            tail = len(source.samples) * source.ticks - 301
            rounded = ceil(Fraction(301 * 1001, source.clock))
            edits = ((-1, 3), (tail, rounded), (-1, 2), (1933, 23), (-1, 1), (1933, 23), (-1, 4))
            targets = [speakers]
            if self.caps["features"]["scene_binaural"] and source.rate == 48000:
                targets.append("binaural")
            for target in targets:
                for origin in (None, ORIGIN):
                    with self.subTest(codec=name, target=target, origin=origin):
                        self.check(source, target, edits, 1001, origin)

    def test_open_fragment_and_nonzero_origin(self):
        for name, source, target in self.sources():
            for edits in ((), ((0, 0),), ((-1, 11), (2031, 47), (1933, 0))):
                with self.subTest(codec=name, edits=edits):
                    self.check(source, target, edits, 90000, ORIGIN)

    def test_range_past_32_bit_movie_position(self):
        # A 25-hour leading gap at 48 kHz crosses the 32-bit sample boundary.
        # Read one silent frame and the two media frames on either side of an AU cut.
        raw = self.root / "smooth.dtsuhd"
        source = track(raw)
        full, _ = self.render(raw, "5.1.2", source)
        self.movie.write_bytes(movie(source, ((-1, 90_000_000), (511, 2)), 1000))
        gap = 25 * 3600 * source.rate
        self.ranges.write_text(f"{gap - 1} 3\n", encoding="ascii")
        pcm, report = self.render(self.movie, "5.1.2", source, "--ranges", self.ranges)
        self.assertEqual(report[0]["edited_samples"], gap + 96)
        self.assertEqual(pcm, bytes(8 * 4) + clip(full, 511, 513))

    def test_invalid_edits_and_discontinuous_fragments(self):
        self.ranges.write_text("0 1\n", encoding="ascii")
        for name, source, target in self.sources():
            end = len(source.samples) * source.ticks
            broken = movie(source, (), source.clock, ORIGIN)
            struct.pack_into(">Q", broken, broken.rindex(b"tfdt") + 8, ORIGIN + end - 2 * source.ticks + 1)
            overflow = movie(source, ((-1, 1), (0, 2)), source.clock, ORIGIN)
            struct.pack_into(">Q", overflow, overflow.index(b"elst") + 12, 2**63)
            cases = {
                "discontinuous tfdt": broken,
                "before tfdt": movie(source, ((-2, 17),), source.clock, ORIGIN),
                "movie duration overflow": overflow,
                "one tick over": movie(source, ((0, 2), (end - 301, 302)), source.clock),
                "no media": movie(source, ((-1, 47),), source.clock),
                "open regular": movie(source, ((0, 0),), source.clock),
                "open before final": movie(source, ((3, 0), (7, 12)), source.clock, ORIGIN),
            }
            for reason, data in cases.items():
                with self.subTest(codec=name, reason=reason):
                    self.movie.write_bytes(data)
                    info, = self.invoke("tracks", self.movie)
                    self.assertFalse(info["codec_supported"])
                    self.invoke("inspect", self.movie, reject=True)
                    for options in ((), ("--ranges", self.ranges)):
                        self.invoke("render", self.movie, "--target", target, "-o", self.wave, *options, reject=True)
                        self.assertEqual(set(self.work.iterdir()), {self.movie, self.ranges})

    def test_gap_only_export_and_late_error_rollback(self):
        source = track(self.root / "smooth.dtsuhd", repeat=2, edits=((-1, 30), (550, 512), (-1, 9)))
        data, offsets = mp4(source, movie_clock=90000)
        self.movie.write_bytes(data)
        self.ranges.write_text("0 16\n", encoding="ascii")
        pcm, _ = self.render(self.movie, "5.1.2", source, "--ranges", self.ranges)
        self.assertEqual(pcm, bytes(16 * 8 * 4))

        def reject():
            before = {p: p.read_bytes() for p in self.work.iterdir()}
            self.invoke("render", self.movie, "--target", "5.1.2", "--ranges", self.ranges,
                        "--overwrite", "-o", self.wave, reject=True)
            self.assertEqual({p: p.read_bytes() for p in self.work.iterdir()}, before)

        # The first request succeeds. Frame 294 lies just past the trailing gap.
        self.ranges.write_text("0 16\n294 1\n", encoding="ascii")
        reject()
        # Even a gap-only export validates the last predictive metadata CRC.
        self.ranges.write_text("0 16\n", encoding="ascii")
        data[offsets[0][-1] + 13] ^= 1
        self.movie.write_bytes(data)
        reject()


if __name__ == "__main__":
    cli, fixture = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
