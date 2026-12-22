# SPDX-License-Identifier: Apache-2.0
"""DTS Core output clocks, explicit programmes and seekable file presentations."""
import json
from pathlib import Path
from struct import pack
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, mkv_audio, wav_payload
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track
from dts_express_container import movie, mkv_entry
from fixtures.dts_embedded import (aligned_units, alignment_parts, asset, core_parts, embedded, joined_core,
                                   multiplex, split, split_core)
from fixtures.dts_mix import Direct, mix_au

CORE = "--dts-native-core"
MA = "--dts-native-xll-core"
HRA = "--dts-native-hra"
MIX = "--dts-native-mix"
OBJECTS = "--dts-native-objects"
HEIGHTS = "--dts-native-fixed-heights"
MONO = ["--dts-native-mono-a", "--dts-native-mono-b"]


class CoreContainer(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([fixture, cls.root], check=True)
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))

    def invoke(self, *args):
        p = subprocess.run([cli, *args], text=True, capture_output=True)
        self.assertEqual(p.returncode, 0, (args, p.stderr))
        return rows(p.stdout)

    def render(self, path, mode, *options, ears=False, channels=2):
        target = ("--target", "binaural") if ears else ("--target", "2.0", "--adapt-bed")
        if channels == 12:
            target = ("--target", "7.1.4")
        dest = self.root / "out.wav"
        self.invoke("render", path, mode, *target, *options, "-o", dest, "--overwrite")
        return wav_payload(dest)

    def ranges(self, path, mode, expected, cut, *options, ears=False, channels=2):
        schedule = self.root / "ranges.tsv"
        cuts = [(len(expected) // (channels * 4) - 15, 15), (cut - 9, 64), (0, 17), (cut - 9, 64)]
        schedule.write_text("".join(f"{a} {n}\n" for a, n in cuts), encoding="ascii")
        got = self.render(path, mode, *options, "--ranges", schedule, "--interval", "256",
                          ears=ears, channels=channels)
        self.assertEqual(got, b"".join(clip(expected, a, a + n, channels) for a, n in cuts))

    def check_spans(self, src, units, distances, *options, offsets=None, mode=CORE, samples=512, preroll=0):
        frames = [f for f in self.invoke("inspect", src, mode, *options) if f["type"] == "frame"]
        self.assertEqual(len(frames), len(distances))
        index = preroll
        byte = sum(map(len, units[:preroll]))
        for frame, distance in zip(frames, distances):
            size = sum(map(len, units[index:index + distance]))
            start = byte if offsets is None else offsets[index]
            self.assertEqual((frame["au"], frame["exss_core_aus"], frame["source_byte"],
                              frame["access_unit_bytes"], frame["start_sample"], frame["sample_count"]),
                             (index, distance, start, size, index * samples, distance * samples))
            index += distance
            byte += size
        self.assertEqual(index, len(units))
        return frames

    def test_variable_core_spans(self):
        # Each group starts with just the sync word. Its remaining fragments
        # inherit the ExSS fields and finish both the header and the audio.
        distances = (2, 8, 4)
        original = self.root / "variable.dts"
        src = self.root / "variable-exss.dts"
        cores = [hd(self.root / f"core-span-{512 * n}.dts").samples[i] for i, n in enumerate(distances)]
        units = []
        for core, n in zip(cores, distances):
            cuts = (4, *range(256, len(core), 128))
            units.extend(split_core(core, n, cuts=cuts, inherit=True))
        original.write_bytes(b"".join(cores))
        src.write_bytes(b"".join(units))
        self.check_spans(src, units, distances)
        if self.caps["dts_native_core_seek"]:
            expected = self.render(original, CORE)
            self.assertEqual(len(expected), sum(distances) * 512 * 8)
            self.assertTrue(any(expected))
            self.assertTrue(self.render(src, CORE) == expected)
            self.ranges(src, CORE, expected, 1024)
        if self.caps["dts_native_core_binaural_seek"]:
            expected = self.render(original, CORE, ears=True)
            self.assertTrue(self.render(src, CORE, ears=True) == expected)
            self.ranges(src, CORE, expected, 5120, ears=True)

    def test_split_dual_mono_header(self):
        # AMODE 1 (A+B) occurs in the continuation. The ExSS directory
        # declares two encoded signals without an L/R speaker assignment.
        cores = hd(self.root / "core-span-1024.dts").samples
        dual = [c[:8] + bytes([(c[8] & 0x3f) | 0x40]) + c[9:] for c in cores]
        raw, src = self.root / "dual-span.dts", self.root / "dual-span.mkv"
        raw.write_bytes(b"".join(dual))
        units = tuple(u for c in dual for u in split_core(c, 2, cuts=(4,), speaker_mask=False))
        src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 0, "ebml", 64)]))
        track, = self.invoke("tracks", src)
        self.assertTrue(track["codec_supported"], track)
        self.assertEqual((track["channels"], track["dts_mono_options"]), (1, MONO))
        for option in MONO:
            self.check_spans(src, units, (2, 2, 2), mode=option)
            if self.caps["dts_native_core_seek"]:
                expected = self.render(raw, option)
                self.assertTrue(self.render(src, option) == expected)
                self.ranges(src, option, expected, 1024)

    def test_split_core_clock_in_ma(self):
        # Construction 21. The 48 kHz Core's AMODE and clock arrive in
        # the second fragment, after the first 192 kHz XLL contribution.
        original = self.root / "core-span-1024.dts"
        extensions = iter(hd(self.root / "ma-192000.dts", repeat=2).samples)
        units = []
        for core in hd(original).samples:
            for i, piece in enumerate((core[:4], core[4:])):
                part = asset(piece, kind=21, rate=192000, extra=split(next(extensions))[1],
                             sync=not i, distance=2)
                units.append(multiplex((part,), order=(0,), masks=(1,), links=(0,)))
        edits = ((490, 640), (1530, 1330))
        config = pack(">IIIBIHB", 192000, 0, 0, 24, 2 << 30 | 21 << 25 | 31 << 18, 2, 0)
        track = Track(tuple(units), 512, 192000, config, 48000, edits, fourcc=b"dtsh")
        src = self.root / "core-clock.mp4"
        data, offsets = movie(track, movie_clock=48000, fragmented=True, fragment_size=3)
        src.write_bytes(data)
        report, = self.invoke("tracks", src)
        profile = (192000, MA) if self.caps["dts_native_xll_core_double_rate"] else (48000, CORE)
        self.assertEqual((report["sample_rate"], report["dts_profile_option"]), profile, report)
        self.check_spans(src, units, (2, 2, 2), offsets=offsets[0])
        if self.caps["dts_native_core_seek"]:
            full = self.render(original, CORE)
            expected = b"".join(clip(full, a, a + n, 2) for a, n in edits)
            self.assertTrue(self.render(src, CORE) == expected)
            self.ranges(src, CORE, expected, 640)
        if self.caps["dts_native_xll_core_double_rate"]:
            self.check_spans(src, units, (2, 2, 2), offsets=offsets[0], mode=MA, samples=2048)
            if self.caps["dts_native_xll_core_seek"]:
                raw = self.root / "core-clock.dts"
                raw.write_bytes(b"".join(units))
                full = self.render(raw, MA)
                expected = b"".join(clip(full, 4 * a, 4 * (a + n), 2) for a, n in edits)
                self.assertTrue(self.render(src, MA) == expected)
                self.ranges(src, MA, expected, 4 * 640)

    def test_split_mix_and_individual_tracks(self):
        if not self.caps["dts_native_hra"]:
            self.skipTest("requires HRA")
        hra = hd(self.root / "xxch-5.dts", repeat=3).samples[:8]
        ma = hd(self.root / "ma-stereo.dts", repeat=2).samples
        src = self.root / "mix.mkv"
        # The first catalogue entry consumes four AUs, while two more
        # entries need the original first packet and separate asset clocks.
        for a, b in ((4, 2), (1, 4)):
            primary = alignment_parts(hra, a, kind=20, channels=8, mix=True)
            secondary = alignment_parts(ma, b, mix=True)
            units = tuple(mix_au(pair, (None, Direct(61)), channels=(8, 2), layouts=(0x84b,),
                                 order=(i % 2, 1 - i % 2))
                          for i, pair in enumerate(zip(primary, secondary)))
            laces = (b"".join(units[:3]), b"".join(units[3:6]), b"".join(units[6:]))
            src.write_bytes(matroska_tracks([mkv_entry(8)], [(1, 0, laces, 5_000_000, "ebml", 85)]))
            entries = self.invoke("tracks", src)[0]["dts_presentations"]
            for i, (mode, distance, cap) in enumerate(((MIX, 4, "exss_mix"), (HRA, a, "hra"), (MA, b, "xll_core"))):
                with self.subTest(primary=a, secondary=b, profile=mode):
                    self.assertEqual(entries[i].get("dts_profile_option"), mode, entries[i])
                    if distance > 1:
                        self.assertEqual(entries[i]["exss_core_aus"], distance)
                    opts = ("--presentation", str(i))
                    self.check_spans(src, units, (distance,) * (8 // distance), *opts, mode=mode)
                    if self.caps[f"dts_native_{cap}_seek"] and self.caps["scene_adapt_bed"]:
                        raw = self.root / "mix.dts"
                        raw.write_bytes(b"".join(units))
                        expected = self.render(raw, mode, *opts)[:-240 * 8]
                        self.assertTrue(self.render(src, mode, *opts) == expected)
                        self.ranges(src, mode, expected, 2048, *opts)

    def test_xll_preroll_inside_split_core(self):
        if not self.caps["dts_native_xll_core_double_rate"]:
            self.skipTest("requires high-rate residuals")
        # Every fourth AU begins a primary Core. The secondary begins
        # every second AU but its first XLL is due in AU 1 of the group.
        ma = hd(self.root / "ma-192000.dts", repeat=3).samples[:8]

        def sequence(a, b, wait):
            first = alignment_parts(ma, a, rate=192000, mix=True)
            second = alignment_parts(ma, b, rate=192000, mix=True, buffered=wait)
            return tuple(mix_au(pair, (None, Direct(61)), rates=(192000, 192000),
                                order=(i % 2, 1 - i % 2))
                         for i, pair in enumerate(zip(first, second)))

        units = sequence(4, 2, True)
        edits = ((511, 2048), (3211, 810))
        config = pack(">IIIBIHB", 192000, 0, 0, 24, 2 << 30 | 21 << 25 | 31 << 18, 2, 0x80)
        track = Track(units, 512, 192000, config, 48000, edits, fourcc=b"dtsh")
        data, offsets = movie(track, movie_clock=48000, fragmented=True, fragment_size=3)
        src = self.root / "preroll.mp4"
        src.write_bytes(data)
        entries = self.invoke("tracks", src)[0]["dts_presentations"]
        ref = self.root / "no-delay.dts"
        ref.write_bytes(b"".join(sequence(1, 1, False)))
        for i, mode, distances, cap in ((0, MIX, (3, 4), "exss_mix"), (2, MA, (1, 2, 2, 2), "xll_core")):
            with self.subTest(profile=mode):
                entry = entries[i]
                self.assertEqual(entry.get("dts_profile_option"), mode, entry)
                self.assertEqual((entry["xll_preroll_aus"], entry["xll_preroll_samples"],
                                  entry["dts_start_option"]), (1, 2048, "--dts-start-at-xll"))
                opts = ("--presentation", str(i))
                start = (*opts, entry["dts_start_option"])
                self.check_spans(src, units, distances, *start, mode=mode, samples=2048,
                                 offsets=offsets[0], preroll=1)
                if self.caps[f"dts_native_{cap}_seek"] and self.caps["scene_adapt_bed"]:
                    full = self.render(ref, mode, *opts)
                    expected = b"".join(clip(full, 4 * max(512, a), 4 * (a + n), 2) for a, n in edits)
                    self.assertTrue(self.render(src, mode, *start) == expected)
                    self.ranges(src, mode, expected, 4 * 2047, *start)

    def test_wider_bed_in_split_core(self):
        # The compatible Core and the XLL bed have the same rate but
        # different speaker layouts. Only the first AU has static fields.
        ma = hd(self.root / "d4-history.dts").samples[:4]
        units = aligned_units(ma, 4, buffered=True)
        src = self.root / "wider.mkv"
        src.write_bytes(matroska_tracks([mkv_entry(8)], [(1, 0, units, 0, "ebml", 43)]))
        track, = self.invoke("tracks", src)
        self.assertEqual(track.get("dts_profile_option"), OBJECTS, track)
        self.assertEqual((track["xll_preroll_aus"], track["dts_start_option"]), (1, "--dts-start-at-xll"))
        self.check_spans(src, units, (3,), track["dts_start_option"], mode=MA, preroll=1)

    def test_xll_arrival_after_core_period_change(self):
        # AU 0 is a complete 5.1 Core. The 7.1 XLL and objects arrive
        # at AU 2, either at a fresh Core sync or inside a longer Core.
        cores, extra = zip(*(split(au) for au in hd(self.root / "d4-history.dts").samples[:3]))
        coded = joined_core(cores[1:])
        pieces = (extra[2][:4], extra[2][4:32], extra[2][32:])
        for period, references in ((1, cores), (2, (cores[0], coded[:4], coded[4:]))):
            units = []
            for i, core in enumerate(references):
                part = asset(core, kind=21, channels=8, static=not i, extra=pieces[i],
                             delay=2, offset=None if i else 0, sync=period == 1 or i != 2,
                             distance=period if i else 1)
                units.append(multiplex((part,), order=(0,), masks=(1,), links=(0,), static=not i))
            mkv = self.root / "period.mkv"
            mkv.write_bytes(matroska_tracks([mkv_entry(8)], [(1, 0, tuple(units), 0, "ebml", 32)]))
            row, = self.invoke("tracks", mkv)
            self.assertEqual(row.get("dts_profile_option"), OBJECTS, row)
            opts = () if period == 1 else ("--dts-start-at-xll",)
            self.assertEqual(row.get("dts_start_option"), opts[0] if opts else None)
            for mode in (MA, OBJECTS):
                frames = self.check_spans(mkv, units, (1,) if opts else (1, 1, 1), *opts,
                                          mode=mode, preroll=2 if opts else 0)
                self.assertEqual([f["compatibility_fallback"] for f in frames],
                                 [False] if opts else [True, True, False])
        # An MP4 edit hides the prefix. Both presentations now prime
        # automatically, retaining their original sample and byte origins.
        config = pack(">IIIBIHB", 48000, 0, 0, 24, 21 << 25 | 31 << 18, 0x84b, 0)
        track = Track(tuple(units), 512, 48000, config, 48000, ((1024, 512),), fourcc=b"dtsh", waveforms=8)
        mp4 = self.root / "period.mp4"
        data, offsets = movie(track, movie_clock=48000)
        mp4.write_bytes(data)
        for mode in (MA, OBJECTS):
            self.check_spans(mp4, units, (1,), mode=mode, offsets=offsets[0], preroll=2)

    def test_spatial_metadata_error(self):
        # Corrupt only the metadata CRC preceding the last waveform set
        # in AU 2. The compatibility XLL bed remains independently usable.
        ma = hd(self.root / "d4-history.dts").samples[:4]
        units = list(aligned_units(ma, 4))
        damaged = bytearray(units[2])
        damaged[damaged.rindex(bytes.fromhex("0334388c4f")) - 1] ^= 1
        units[2] = bytes(damaged)
        src = self.root / "metadata.mkv"
        src.write_bytes(matroska_tracks([mkv_entry(8)], [(1, 0, units, 0, "ebml", 43)]))
        track, = self.invoke("tracks", src)
        self.assertEqual(track.get("dts_profile_option"), MA, track)
        self.assertTrue(track.get("dts_spatial_diagnostic"), track)
        self.check_spans(src, units, (4,), mode=MA)
        rejected = subprocess.run([cli, "inspect", src, OBJECTS], capture_output=True, text=True)
        self.assertEqual(rejected.returncode, 1)
        error, = (json.loads(line) for line in rejected.stderr.splitlines() if line.startswith("{"))
        self.assertEqual((error["au"], error["byte"], error["sample"]), (0, 0, 0))

    def test_point_timeline(self):
        def positions(frames):
            return sorted((u["begin_sample"], u["end_sample"], u["element_id"], u["last"]["position"])
                          for f in frames for u in f["updates"])

        for name, channels, points, period in (("d0-51", 6, 1, 2), ("d1-position", 8, 2, 4),
                                                ("d4-history", 8, 5, 8)):
            with self.subTest(scene=name):
                units = hd(self.root / (name + ".dts"), repeat=4).samples[:8]
                src = self.root / "motion.dts"
                src.write_bytes(b"".join(units))
                ordinary = [row for row in self.invoke("inspect", src, OBJECTS) if row["type"] == "frame"]
                expected = positions(ordinary)
                self.assertEqual(len(expected), 8 * points)
                self.assertNotEqual(expected[0][3], expected[points][3])
                parts = aligned_units(units, period, channels=channels)
                src.write_bytes(b"".join(parts))
                grouped = self.check_spans(src, parts, (period,) * (8 // period), mode=OBJECTS)
                self.assertEqual(positions(grouped), expected)
                for row in grouped:
                    self.assertEqual(row["dts_active_ids"], list(range(points)))
                    self.assertEqual(row["elements"], ordinary[row["au"]]["elements"])

    def test_spatial_tracks_and_edits(self):
        # Movie edits cross both a position update and a group boundary.
        edits = ((900, 1390), (3241, 830))
        for name, mode, cap in (("d4-history", OBJECTS, "hd"), ("fixed", HEIGHTS, "fixed_heights")):
            source = hd(self.root / (name + ".dts"), repeat=3).samples[:8]
            if mode == HEIGHTS:
                source = (*source[:2], (self.root / "residual.dts").read_bytes(), *source[3:])
            for delay in (0, 1):
                with self.subTest(name=name, delay=delay):
                    units = aligned_units(source, 4, buffered=delay)
                    option = ("--dts-start-at-xll",) if delay else ()
                    raw = self.root / "ordinary.dts"
                    raw.write_bytes(b"".join(aligned_units(source, 1, buffered=delay)))
                    # Preserve the lossless arrival time: AU 0 of a delayed
                    # object stream carries no initial position to unfold.
                    render = self.caps[f"dts_native_{cap}_seek"]
                    if render:
                        whole = self.render(raw, mode, *option, channels=12)
                        self.assertEqual(len(whole), (8 - delay) * 512 * 12 * 4)
                    config = pack(">IIIBIHB", 48000, 0, 0, 24, 21 << 25 | 31 << 18, 0x84b, 0)
                    track = Track(units, 512, 48000, config, 48000, edits, fourcc=b"dtsh", waveforms=8)
                    mp4 = self.root / "spatial.mp4"
                    data, offsets = movie(track, movie_clock=48000, fragmented=True, fragment_size=3)
                    mp4.write_bytes(data)
                    mkv = self.root / "spatial.mkv"
                    laces = (b"".join(units[:3]), b"".join(units[3:6]), b"".join(units[6:]))
                    mkv.write_bytes(matroska_tracks([mkv_entry(8)], [(1, 0, laces, 5_000_000, "ebml", 85)]))
                    for src in (mp4, mkv):
                        row, = self.invoke("tracks", src)
                        self.assertEqual(row.get("dts_profile_option"), mode, row)
                        # The MP4 edits already discard AU 0. Matroska retains it.
                        opts = option if src == mkv else ()
                        self.assertEqual(row.get("dts_start_option"), opts[0] if opts else None)
                        if delay:
                            self.assertEqual((row["xll_preroll_aus"], row["xll_preroll_samples"]), (1, 512))
                        frames = self.check_spans(src, units, (4 - delay, 4), *opts, mode=mode,
                                                  offsets=offsets[0] if src == mp4 else None, preroll=delay)
                        self.assertTrue(all(f["standard_heights"] for f in frames))
                        if mode == OBJECTS:
                            self.assertEqual([f["hd_core_residual"] for f in frames], [True, False])
                        if not render:
                            continue
                        if src == mp4:
                            expected = b"".join(clip(whole, a - delay * 512, a + n - delay * 512, 12)
                                                for a, n in edits)
                            join = edits[0][1]
                        else:
                            expected = whole[:-240 * 12 * 4]
                            join = (4 - delay) * 512
                        self.assertTrue(self.render(src, mode, *opts, channels=12) == expected, src.name)
                        self.ranges(src, mode, expected, join, *opts, channels=12)

    def test_lossless_acquisition_in_only_group(self):
        # The aggregate fallback flag covers AU 0. AUs 1..3 play XLL.
        # No later frame is available for the catalogue to inspect.
        ma = hd(self.root / "ma-stereo.dts").samples
        first = alignment_parts(ma, 1, mix=True)
        second = alignment_parts(ma, 4, mix=True, buffered=True)
        units = tuple(mix_au(pair, (None, Direct(61))) for pair in zip(first, second))
        src = self.root / "one-group.mkv"
        src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 0, "ebml", 43)]))
        entries = self.invoke("tracks", src)[0]["dts_presentations"]
        for i, mode in ((0, MIX), (2, MA)):
            with self.subTest(profile=mode):
                self.assertEqual(entries[i].get("dts_profile_option"), mode, entries[i])
                self.assertNotIn("dts_start_option", entries[i])
                frame, = self.check_spans(src, units, (4,), "--presentation", str(i), mode=mode)
                self.assertTrue(frame["compatibility_fallback"])

    def test_laced_core_spans(self):
        original = self.root / "core-span-2048.dts"
        units = tuple(u for core in hd(original).samples for u in split_core(core, 4))
        # Three AUs per lace, four per Core. Both Block cuts lie inside
        # the middle Core, which retains its first and last 256 samples.
        laces = [b"".join(units[i:i + 3]) for i in range(0, len(units), 3)]
        src = self.root / "spans.mkv"
        for mode in ("xiph", "fixed", "ebml"):
            with self.subTest(lacing=mode):
                src.write_bytes(matroska_tracks([mkv_entry(2)],
                                [(1, 0, laces[:2], 16_000_000, mode, 64),
                                 (1, 64, laces[2:], -16_000_000, mode, 64)]))
                track, = self.invoke("tracks", src)
                self.assertTrue(track["codec_supported"], track)
                self.assertEqual((track["dts_profile_option"], track["exss_core_aus"]), (CORE, 4))
                frames = self.check_spans(src, units, (4, 4, 4))
                self.assertEqual([(f["packet"], f["packet_offset"]) for f in frames],
                                 [(0, 0), (1, len(units[3])), (2, len(units[6]) + len(units[7]))])
                if self.caps["dts_native_core_seek"]:
                    plain = self.render(original, CORE)
                    expected = clip(plain, 0, 2304, 2) + clip(plain, 3840, 6144, 2)
                    self.assertTrue(self.render(src, CORE) == expected)
                    self.ranges(src, CORE, expected, 2304)

    def test_core_spans_across_movie_edits(self):
        # One programme has four fragments per frame and the other has
        # twelve full frames. Alternate physical order at every AU.
        long = self.root / "core-span-2048.dts"
        parts = [part for core in hd(long).samples for part in core_parts(core, 4)]
        other = hd(self.root / "core-varying.dts", repeat=4).samples
        short = self.root / "short.dts"
        short.write_bytes(b"".join(other))
        units = tuple(multiplex((asset(core), part), order=(i % 2, 1 - i % 2), masks=(2, 1), links=(1, 0))
                      for i, (core, part) in enumerate(zip(other, parts)))
        edits = ((488, 662), (1961, 562), (4781, 954))
        config = pack(">IIIBIHB", 48000, 0, 0, 24, 19 << 25 | 31 << 18, 2, 0x80)
        track = Track(units, 512, 48000, config, 48000, edits, fourcc=b"dtsh")
        src = self.root / "spans.mp4"
        for frag in (False, True):
            # Separate mdats in a flat movie and one mdat per moof in a
            # fragmented movie. Neither stores a complete Core contiguously.
            data, offsets = movie(pcm_track(), track, movie_clock=48000, fragmented=frag,
                                  fragment_size=3, separate_mdats=not frag)
            src.write_bytes(data)
            programmes = self.invoke("tracks", src)[1]["dts_presentations"]
            for i, (original, distance) in enumerate(((long, 4), (short, 1))):
                with self.subTest(fragmented=frag, distance=distance):
                    entry = programmes[i]
                    self.assertTrue(entry["codec_supported"], entry)
                    self.assertEqual((entry["asset_index"], entry["dts_profile_option"]), (1 - i, CORE))
                    opts = ("--stream", "1", "--presentation", str(i))
                    counts = (distance,) * (len(units) // distance)
                    frames = self.check_spans(src, units, counts, *opts, offsets=offsets[1])
                    self.assertEqual([(f["packet"], f["packet_position"], f["exss_asset"]) for f in frames],
                                     [(k, offsets[1][k], 1 - i) for k in range(0, len(units), distance)])
                    if self.caps["dts_native_core_seek"]:
                        plain = self.render(original, CORE)
                        expected = b"".join(clip(plain, a, a + n, 2) for a, n in edits)
                        self.assertTrue(self.render(src, CORE, *opts) == expected)
                        self.ranges(src, CORE, expected, edits[0][1], *opts)

        # The first split Core ends four bytes short of FSIZE. Both sample
        # tables and the other programme remain complete across the moof.
        bad_core = hd(long).samples[0][:-4]
        bad_parts = core_parts(bad_core, 4, cuts=(128, 256, 384))
        prefix = tuple(multiplex((asset(c), part), order=(0, 1), masks=(2, 1), links=(1, 0))
                       for c, part in zip(other, bad_parts))
        track = Track(prefix, 512, 48000, config, fourcc=b"dtsh")
        data, offsets = movie(track, fragmented=True, fragment_size=3)
        src.write_bytes(data)
        entry, = self.invoke("tracks", src)
        self.assertEqual([p["codec_supported"] for p in entry["dts_presentations"]], [False, True])
        rejected = subprocess.run([cli, "inspect", src, CORE, "--presentation", "0"],
                                  capture_output=True, text=True)
        self.assertEqual(rejected.returncode, 1, rejected.stderr)
        error, = (json.loads(line) for line in rejected.stderr.splitlines() if line.startswith("{"))
        self.assertEqual((error["status"], error["au"], error["byte"], error["sample"]),
                         (-7, 3, offsets[0][3], 0))

    def test_programmes_and_partial_windows(self):
        raw = self.root / "core-dual.dts"
        units = hd(raw).samples
        src = self.root / "dual.mkv"
        # Two AUs in the first lace, one in the second. Remove 240 samples
        # from the whole Block, crossing the last 193-sample termination AU.
        src.write_bytes(matroska_tracks([mkv_audio(b"A_DTS", channels=2)],
                        [(1, 0, (units[0] + units[1], units[2]), 5_000_000, "ebml", 22)]))
        entry, = self.invoke("tracks", src)
        self.assertTrue(entry["codec_supported"])
        self.assertEqual((entry["channels"], entry["dts_mono_options"]), (1, MONO))
        self.assertNotIn("dts_profile_option", entry)
        result = subprocess.run([cli, "inspect", src, CORE], capture_output=True)
        self.assertEqual(result.returncode, 1)
        mixes = []
        for option in MONO:
            info = self.invoke("inspect", src, option)
            frames = [f for f in info if f["type"] == "frame"]
            self.assertEqual([(f["source_byte"], f["start_sample"], f["sample_count"],
                               f.get("core_padding_samples", 0)) for f in frames],
                             [(0, 0, 512, 0), (192, 512, 351, 31), (384, 863, 193, 1)])
            if not self.caps["dts_native_core_seek"]:
                continue
            pcm = self.render(raw, option)
            self.assertEqual(len(pcm), 1056 * 8)
            self.assertTrue(any(pcm))
            mixes.append(pcm)
            self.ranges(raw, option, pcm, 832)
            cropped = self.render(src, option)
            self.assertEqual(cropped, pcm[:816 * 8])
            self.ranges(src, option, cropped, 512)
        if mixes:
            self.assertNotEqual(*mixes)
        if self.caps["dts_native_core_binaural_seek"]:
            pcm = self.render(raw, MONO[1], ears=True)
            self.assertEqual(len(pcm), 1056 * 8)
            self.ranges(raw, MONO[1], pcm, 863, ears=True)

    def test_coded_profiles(self):
        profiles = [("core-varying", CORE, 48000, 2, 1), ("xch", "--dts-native-es", 48000, 7, 2)]
        if self.caps["dts_native_x96"]:
            profiles.append(("x96", "--dts-native-96-24", 96000, 1, 4))
        for name, mode, rate, channels, construction in profiles:
            with self.subTest(mode=mode):
                raw = self.root / f"{name}.dts"
                units = hd(raw).samples
                ticks = 512 * rate // 48000
                flags = (int(rate == 96000) << 30 | construction << 25 | int(channels == 7) << 24 |
                         {1: 0, 2: 2, 7: 9}[channels] << 18 | len(units[0]) << 4)
                ddts = pack(">IIIBIHB", rate, 0, 0, 24, flags, {1: 1, 2: 2, 7: 31}[channels], 0)
                track = Track(units, ticks, rate, ddts, rate, ((32, 640), (2 * ticks, 320)),
                              fourcc=b"dtsc", waveforms=channels)
                if self.caps["dts_native_core_seek"]:
                    original = self.render(raw, mode)
                    self.assertEqual(len(original), 3 * ticks * 8)
                    if mode == CORE:
                        dst = self.root / "stereo.f32le"
                        subprocess.run([streams, "decode", "dts-core", raw, dst], check=True, capture_output=True)
                        self.assertEqual(original, dst.read_bytes())
                    self.ranges(raw, mode, original, ticks)
                for frag in (False, True):
                    src = self.root / "selected.mp4"
                    data, positions = movie(pcm_track(), track, movie_clock=rate, fragmented=frag, fragment_size=2)
                    src.write_bytes(data)
                    entry = self.invoke("tracks", src)[1]
                    self.assertEqual((entry["dts_profile_option"], entry["channels"], entry["sample_rate"]),
                                     (mode, channels, rate))
                    opts = ("--stream", "1")
                    info = self.invoke("inspect", src, mode, *opts)
                    self.assertEqual([r["source_byte"] for r in info if r["type"] == "frame"], positions[1])
                    if self.caps["dts_native_core_seek"]:
                        pcm = self.render(src, mode, *opts)
                        self.assertEqual(pcm, clip(original, 32, 672, 2) + clip(original, 2 * ticks, 2 * ticks + 320, 2))
                        self.ranges(src, mode, pcm, 640, *opts)
                    if rate == 96000:
                        base = self.invoke("inspect", src, CORE, *opts)
                        self.assertEqual(base[0]["sample_rate"], 48000)
                        if self.caps["dts_native_core_seek"]:
                            compatible = self.render(src, CORE, *opts)
                            self.assertEqual(len(compatible), 480 * 8)
                            self.ranges(src, CORE, compatible, 320, *opts)

                # Keep the sample entry, AU bytes and edits, contradict
                # just the decoder rate or the extension identifier.
                ddts_at = data.index(b"ddts") + 4
                for field in (0, 13):
                    changed = bytearray(data)
                    changed[ddts_at + field] ^= 2
                    src.write_bytes(changed)
                    self.assertFalse(self.invoke("tracks", src)[1]["codec_supported"])
                    rejected = subprocess.run([cli, "inspect", src, mode, *opts], capture_output=True)
                    self.assertEqual(rejected.returncode, 1)

    def test_in_asset_presentations(self):
        def pack_core(src, stream=None):
            dst = self.root / 'core.iec'
            mode = 'dts' if stream is None else 'dts-compatible'
            opts = [] if stream is None else ['--coded-stream', str(stream), '--presentation', '0']
            subprocess.run([streams, 'pack', mode, src, dst, *opts], check=True, capture_output=True)
            wire = dst.read_bytes()
            dst.unlink()
            return wire

        cases = [('ma-stereo', 19, 2, 48000, CORE, 'core'),
                 ('ma-stereo', 21, 2, 48000, '--dts-native-xll-core', 'xll_core'),
                 ('fixed', 21, 8, 48000, '--dts-native-fixed-heights', 'fixed_heights'),
                 ('d4-history', 21, 8, 48000, '--dts-native-objects', 'hd')]
        if self.caps['dts_native_hra']:
            cases.append(('xxch-5', 20, 8, 48000, '--dts-native-hra', 'hra'))
        if self.caps['dts_native_xll_core_double_rate']:
            cases.append(('ma-192000', 21, 2, 192000, '--dts-native-xll-core', 'xll_core'))
        for name, kind, channels, rate, option, profile in cases:
            with self.subTest(name=name, kind=kind):
                original = self.root / f'{name}.dts'
                # The five-point stream splits XLL after its first four
                # bytes. Keep the residual and its Core on the same AU.
                delayed = name == 'd4-history'
                original_units = hd(original).samples
                units = embedded(original_units, kind, channels, rate, buffered=delayed)
                standalone = self.root / 'separate.dts'
                standalone.write_bytes(b''.join(split(au)[0] for au in original_units))
                expected_wire = pack_core(standalone)
                ticks = 512 * rate // 48000
                layout = 2 if channels == 2 else 0x84b
                flags = (2 if ticks == 2048 else 0) << 30 | kind << 25 | 31 << 18
                config = pack('>IIIBIHB', rate, 0, 0, 24, flags, layout, 0)
                track = Track(units, 512, rate, config, 48000, ((32, 640), (1024, 320)),
                              fourcc=b'dtsh', waveforms=channels)
                ref = self.root / 'd4-pbr.dts' if delayed else original
                can_render = self.caps[f'dts_native_{profile}_seek'] and self.caps['scene_adapt_bed']
                if can_render:
                    full = self.render(ref, option)
                    self.assertTrue(any(full))
                for fragmented in (False, True):
                    source = self.root / 'embedded.mp4'
                    data, offsets = movie(pcm_track(), track, movie_clock=48000, fragmented=fragmented,
                                          fragment_size=2)
                    source.write_bytes(data)
                    self.assertTrue(pack_core(source, 1) == expected_wire)
                    row = self.invoke('tracks', source)[1]
                    self.assertEqual(row.get('dts_profile_option'), option, row)
                    opts = ('--stream', '1')
                    frames = [r for r in self.invoke('inspect', source, option, *opts) if r['type'] == 'frame']
                    self.assertEqual([f['source_byte'] for f in frames], offsets[1])
                    if delayed:
                        self.assertTrue(frames[0]['compatibility_fallback'])
                        self.assertEqual([f['au'] for f in frames if f['hd_core_residual']], [2])
                        self.assertEqual(frames[2]['dts_active_ids'], list(range(5)))
                    if can_render:
                        factor = rate // 48000
                        expected = clip(full, 32 * factor, 672 * factor, 2) + clip(full, 1024 * factor, 1344 * factor, 2)
                        self.assertTrue(self.render(source, option, *opts) == expected)
                        self.ranges(source, option, expected, 640 * factor, *opts)
                # Neither a separate Core layout nor a separate size is
                # signalled for these three dtsh sample constructions.
                ddts = data.index(b'ddts') + 4
                for byte, mask in [(13, 2), (14, 4), (16, 16)]:
                    bad = bytearray(data)
                    bad[ddts + byte] ^= mask
                    source.write_bytes(bad)
                    self.assertFalse(self.invoke('tracks', source)[1]['codec_supported'])
                source = self.root / 'embedded.mkv'
                source.write_bytes(matroska_tracks([mkv_entry(channels, rate)],
                                   [(1, 0, (units[0] + units[1], *units[2:]), 5_000_000, 'ebml', 32)]))
                self.assertTrue(pack_core(source, 0) == expected_wire)
                self.assertEqual(self.invoke('tracks', source)[0].get('dts_profile_option'), option)
                if can_render:
                    expected = full[:-8 * (rate // 200)]
                    self.assertTrue(self.render(source, option) == expected)
                    self.ranges(source, option, expected, ticks)


if __name__ == "__main__":
    cli, streams, fixture = map(Path, sys.argv[1:4])
    del sys.argv[1:4]
    unittest.main()
