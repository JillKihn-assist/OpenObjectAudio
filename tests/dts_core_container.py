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
from fixtures.dts_embedded import embedded, split

CORE = "--dts-native-core"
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

    def render(self, path, mode, *options, ears=False):
        target = ("--target", "binaural") if ears else ("--target", "2.0", "--adapt-bed")
        dest = self.root / "out.wav"
        self.invoke("render", path, mode, *target, *options, "-o", dest, "--overwrite")
        return wav_payload(dest)

    def ranges(self, path, mode, expected, cut, *options, ears=False):
        schedule = self.root / "ranges.tsv"
        cuts = [(len(expected) // 8 - 15, 15), (cut - 9, 64), (0, 17), (cut - 9, 64)]
        schedule.write_text("".join(f"{a} {n}\n" for a, n in cuts), encoding="ascii")
        got = self.render(path, mode, *options, "--ranges", schedule, "--interval", "256", ears=ears)
        self.assertEqual(got, b"".join(clip(expected, a, a + n, 2) for a, n in cuts))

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
        if self.caps['dts_native_x96']:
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
