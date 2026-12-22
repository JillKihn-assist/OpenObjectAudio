# SPDX-License-Identifier: Apache-2.0
"""DTS-HD file chunks, encoded AU offsets and presentation-clock edits."""
import argparse
from array import array
from pathlib import Path
from struct import pack
import subprocess
import tempfile
import unittest

from cli_tests import get_bits, put_bits, wav_payload
from dts_express_container import express
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from fixtures.dts_embedded import omit_static
from fixtures.dts_hd_file import aupr, chunk, programmes
from fixtures.dts_mix import Direct, mix_au, xll_parts


def wrap(data, count=6, rate=48000, block=512, core_size=192, length=1001, *, delay=537, groups=2, post=False):
    # One presentation. ExSS can contain all assets or follow a Core.
    separate = data.startswith(bytes.fromhex('7ffe8001'))
    ma = rate == 96000 or groups != 2 or not separate
    flags = (8 if separate else 0) | (16 if ma else 0)
    metadata = b''
    if core_size:
        core = pack('>BHHHIx', 0, 48000, round(core_size * 8 * 48 / 512), 2 if groups == 2 else 15, core_size)
        metadata += chunk(b'CORESSMD', core)
    if ma:
        size = len(data) // count - core_size
        metadata += chunk(b'EXTSS_MD', pack('>BHIx', 0, round(size * 8 * 48 / 512), size))
    timing = aupr(0, count, rate, block, delay, length, groups, int(separate) | (4 if ma else 0))
    # Valid coded frames outside STRMDATA must never reach a decoder or packer.
    first = 1 + get_bits(data, 46, 14) if separate else len(data) // count
    decoy = data[:first] + bytes(-first % 4)
    return programmes(data, [timing], before=int(not post), flags=flags, metadata=metadata, decoy=decoy)


class DtsHdFile(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.core = (cls.root / 'core-varying.dts').read_bytes() * 2
        # Remove one spare byte per frame and update Core FSIZE. Two zero
        # bytes at the end of STRMDATA follow six packed 191-byte frames.
        short = bytearray()
        for pos in range(0, len(cls.core), 192):
            frame = bytearray(cls.core[pos:pos + 191])
            put_bits(frame, 46, 14, 190)
            short.extend(frame)
        cls.short = bytes(short)
        cls.ma = (cls.root / 'ma-96000.dts').read_bytes()

    def invoke(self, *cmd):
        p = subprocess.run(cmd, text=True, capture_output=True)
        self.assertEqual(p.returncode, 0, (cmd, p.stderr))
        return rows(p.stdout)

    def compare_output(self, action, mode, raw, src):
        dst = self.root / 'output.bin'

        def run(source):
            report, = self.invoke(args.streams, action, mode, source, dst)
            data = dst.read_bytes()
            dst.unlink()
            return report, data

        report, payload = run(raw)
        actual, output = run(src)
        self.assertEqual(actual, report)
        self.assertTrue(any(payload) and output == payload, f'{action} changed the coded programme')
        return payload

    def test_coded_and_edited_audio(self):
        # Each three-AU MA sequence adds one byte modulo four. The file
        # must carry 3, 2, 1 or 0 terminal alignment bytes, respectively.
        cases = [(self.core, 6, 48000, 512, 192), (self.short, 6, 48000, 512, 191)]
        cases += [(self.ma * n, 3 * n, 96000, 1024, 192) for n in range(1, 5)]
        for data, count, rate, block, size in cases:
            with self.subTest(rate=rate, count=count, size=size):
                raw, src = self.root / 'audio.dts', self.root / 'audio.dtshd'
                raw.write_bytes(data)
                file, base = wrap(data, count, rate, block, size)
                src.write_bytes(file)
                coded = self.invoke(args.streams, 'inspect', 'dts', raw)
                self.assertEqual(len(coded), count)
                self.assertEqual(self.invoke(args.streams, 'inspect', 'dts', src),
                                 [dict(row, offset=base + row['offset']) for row in coded])
                self.compare_output('pack', 'dts-hd' if rate == 96000 else 'dts', raw, src)
                mode = 'dts-xll-core' if rate == 96000 else 'dts-core'
                pcm = self.compare_output('decode', mode, raw, src)
                if args.cli:
                    self.check_cli(src, coded, base, rate, mode, pcm)
                    if rate == 96000 and count == 3:
                        core = self.compare_output('decode', 'dts-core', raw, src)
                        self.check_cli(src, coded, base, rate, 'dts-core', core)

    def check_cli(self, src, coded, base, rate, mode, pcm):
        option = '--dts-native-' + mode[4:]
        output_rate = 48000 if mode == 'dts-core' else rate
        info, *frames, _ = self.invoke(args.cli, 'inspect', src, option)
        if output_rate == rate:
            track, = self.invoke(args.cli, 'tracks', src)
            self.assertTrue(track['codec_supported'], track)
            self.assertEqual((track['dts_profile_option'], track['sample_rate']), (option, rate))
            self.assertEqual(self.invoke(args.cli, 'inspect', src)[1:-1], frames)
        # Retain instants in [537/2, 1538/2) on the compatible Core clock.
        start, end = (537, 1538) if output_rate == rate else (269, 769)
        block = 512 * output_rate // 48000
        samples = block * len(coded)
        self.assertEqual(len(pcm), 8 * samples)
        self.assertEqual([(f['source_byte'], f['access_unit_bytes'], f['start_sample'], f['sample_count'])
                          for f in frames],
                         [(base + r['offset'], r['bytes'], i * block, block) for i, r in enumerate(coded)])
        header = self.check_render(src, (option,), clip(pcm, start, end, 2))
        self.assertEqual(header['decoded_samples'], samples)
        for h in (info, header):
            self.assertEqual(h['sample_rate'], output_rate)
            self.assertEqual((h['format'], h['byte_coordinates'], h['data_offset']), ('dtshd', 'file', base))
            self.assertEqual((h['container_sample_rate'], h['encoder_delay'], h['original_samples']),
                             (rate, 537, 1001))

    def check_render(self, src, options, expected):
        dst, schedule = self.root / 'out.wav', self.root / 'cuts.txt'
        render = (args.cli, 'render', src, *options, '--target', '2.0', '--overwrite', '-o', dst)
        self.invoke(*render)
        active = wav_payload(dst)
        self.assertTrue(active == expected, 'incorrect presentation window')
        length = len(active) // 8
        cuts = ((length - 1, 1), (length // 2 - 19, 47), (0, length))
        schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
        self.invoke(*render, '--ranges', schedule, '--interval', '256')
        self.assertTrue(wav_payload(dst) == b''.join(clip(active, a, a + n, 2) for a, n in cuts))
        header = rows(dst.with_suffix('.wav.jsonl').read_text(encoding='utf-8'))[0]
        self.assertEqual(header['edited_samples'], length)
        return header

    def test_mixed_core_sizes(self):
        # No single CORESSMD frame size describes this packed sequence. Its
        # final AU ends on a DWORD boundary relative only to its own start.
        data = self.short[:2 * 191] + self.core[2 * 192:]
        raw, src = self.root / 'mixed.dts', self.root / 'mixed.dtshd'
        raw.write_bytes(data)
        file, base = wrap(data, core_size=None, post=True)
        src.write_bytes(file)
        coded = self.invoke(args.streams, 'inspect', 'dts', raw)
        pcm = self.compare_output('decode', 'dts-core', raw, src)
        if args.cli:
            self.check_cli(src, coded, base, 48000, 'dts-core', pcm)

    def test_inherited_single_asset(self):
        # An omitted declaration still governs the dynamic mix fields that
        # precede this asset's embedded Core. The default reader and an
        # explicit programme must see exactly the same payload boundaries.
        units = [mix_au((c,), (None,), masks=(1,)) for c in hd(self.root / 'core-varying.dts').samples]
        data = units[0] + b''.join(omit_static(au) for au in units[1:])
        timing = aupr(0, len(units), 48000, 512, 17, 1401)
        src, raw = self.root / 'inherited.dtshd', self.root / 'inherited.dts'
        src.write_bytes(programmes(data, [timing])[0])
        raw.write_bytes(data)
        reference = self.root / 'reference.bin'
        self.invoke(args.streams, 'decode', 'dts-core', self.root / 'core-varying.dts', reference)
        pcm = self.compare_output('decode', 'dts-core', raw, src)
        self.assertTrue(pcm == reference.read_bytes())
        if args.cli:
            frames = self.invoke(args.cli, 'inspect', raw, '--dts-native-core')[1:-1]
            self.assertEqual(len(frames), len(units))
            for selection in ((), ('--presentation', '0')):
                with self.subTest(selection=selection):
                    edited = self.invoke(args.cli, 'inspect', src, *selection)[1:-1]
                    self.assertEqual([f['sample_count'] for f in edited], [512] * len(frames))
                    self.check_render(src, selection, clip(pcm, 17, 1418, 2))

    def test_core_programme_zero(self):
        # A Core-only file has an AUPR-HDR index even without an ExSS directory.
        src, raw = self.root / 'single.dtshd', self.root / 'single.dts'
        src.write_bytes(wrap(self.core)[0])
        raw.write_bytes(self.core)
        pcm = self.compare_output('decode', 'dts-core', raw, src)
        bursts = self.compare_output('pack', 'dts', raw, src)
        dst = self.root / 'single.bin'
        for action, mode, expected in (('decode', 'dts-core', pcm), ('pack', 'dts-compatible', bursts)):
            with self.subTest(action=action):
                cmd = (args.streams, action, mode, src, dst, '--presentation')
                self.invoke(*cmd, '0')
                self.assertTrue(dst.read_bytes() == expected, f'{action} changed the selected Core')
                dst.unlink()
                p = subprocess.run([*cmd, '1'], capture_output=True)
                self.assertEqual(p.returncode, 1, p.stderr)
                self.assertFalse(dst.exists())
        if not args.cli:
            return
        entry, = self.invoke(args.cli, 'programmes', src)
        self.assertEqual((entry['presentation'], entry['dts_profile_option']), (0, '--dts-native-core'))
        active = clip(pcm, 537, 1538, 2)
        for profile in ((), (entry['dts_profile_option'],)):
            with self.subTest(profile=profile):
                opts = (*profile, '--presentation', str(entry['presentation']))
                info, *frames, _ = self.invoke(args.cli, 'inspect', src, *opts)
                self.assertEqual((info['presentation'], len(frames)), (0, 6))
                self.assertEqual(self.check_render(src, opts, active)['presentation'], 0)
                p = subprocess.run([args.cli, 'inspect', src, *profile, '--presentation', '1'], capture_output=True)
                self.assertIn(p.returncode, (1, 2), p.stderr)

    def test_split_xll_preroll(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        data = (self.root / 'ma-96000-split.dts').read_bytes()
        src, ref = self.root / 'split.dtshd', self.root / 'original.f32'
        self.invoke(args.streams, 'decode', 'dts-xll-core', self.root / 'ma-96000.dts', ref)
        option, start = '--dts-native-xll-core', '--dts-start-at-xll'
        # Exposing even one sample of the wait requires the explicit start.
        for delay, length in ((1024, 2048), (1023, 1491)):
            with self.subTest(delay=delay):
                src.write_bytes(wrap(data, 3, 96000, 1024, delay=delay, length=length)[0])
                explicit = self.invoke(args.cli, 'inspect', src, option, start)
                self.assertEqual([(f['au'], f['start_sample']) for f in explicit[1:-1]], [(1, 1024), (2, 2048)])
                expected = clip(ref.read_bytes(), 1024, delay + length, 2)
                self.check_render(src, (option, start), expected)
                track, = self.invoke(args.cli, 'tracks', src)
                self.assertTrue(track['codec_supported'], track)
                self.assertEqual((track['dts_profile_option'], track.get('dts_start_option')),
                                 (option, start if delay < 1024 else None))
                if delay < 1024:
                    for opts in ((), (option,)):
                        p = subprocess.run([args.cli, 'inspect', src, *opts], capture_output=True)
                        self.assertEqual(p.returncode, 1, p.stderr)
                else:
                    self.assertEqual(self.invoke(args.cli, 'inspect', src), explicit)
                    self.check_render(src, (), expected)

        # A file containing only the wait cannot export a lossless sample.
        src.write_bytes(wrap(data, 3, 96000, 1024, delay=0, length=512)[0])
        track, = self.invoke(args.cli, 'tracks', src)
        self.assertFalse(track['codec_supported'])
        self.assertNotIn('dts_start_option', track)

    def test_object_timeline(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        caps, = self.invoke(args.cli, 'capabilities')
        if not (caps['features']['oamd_render'] or caps['features']['truehd_render']):
            self.skipTest('requires 7.1.4 target')
        # Keep an interval across a Core residual and inherited movement.
        # The delayed variant uses one hidden Core-only AU before the scene.
        for delayed in (False, True):
            raw = self.root / ('d4-pbr.dts' if delayed else 'd4-history.dts')
            src, dst = self.root / 'objects.dtshd', self.root / 'objects.wav'
            src.write_bytes(wrap(raw.read_bytes(), 8, groups=0x84b, delay=551, length=3201)[0])
            targets = [('7.1.4', 12)]
            if caps['features']['scene_binaural']:
                targets.append(('binaural', 2))
            for target, channels in targets:
                with self.subTest(delayed=delayed, target=target):
                    def render(path, *opts):
                        self.invoke(args.cli, 'render', path, *opts, '--target', target,
                                    '--overwrite', '-o', dst)
                        return wav_payload(dst)

                    opts = ['--dts-native-objects']
                    if delayed:
                        opts.append('--dts-start-at-xll')
                    first = 551 - 512 * delayed
                    full = render(raw, *opts)
                    edited = render(src)
                    self.assertEqual(len(edited), 3201 * channels * 4)
                    self.assertTrue(edited == clip(full, first, first + 3201, channels))
                    schedule = self.root / 'objects.txt'
                    cuts = [(3200, 1), (460, 720), (0, 1), (460, 720)]
                    schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
                    partial = render(src, '--ranges', schedule, '--interval', '512')
                    self.assertTrue(partial == b''.join(clip(edited, a, a + n, channels) for a, n in cuts))

    def test_object_bed_channels(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        for name, groups, channels in (('d0-51', 15, 6), ('d3', 0x84b, 8)):
            with self.subTest(bed=channels):
                data = (self.root / f'{name}.dts').read_bytes()
                src = self.root / f'{name}.dtshd'
                src.write_bytes(wrap(data, 2, delay=0, length=1024, groups=groups)[0])
                track, = self.invoke(args.cli, 'tracks', src)
                self.assertEqual((track['dts_profile_option'], track['channels']), ('--dts-native-objects', channels))

    def test_express(self):
        if not (self.root / 'express.dts').exists():
            self.skipTest('requires native LBR tables')
        # Only the first AU carries the LBR initialization. The extended
        # case uses 4096 ticks of a 32 kHz clock for 6144 output samples.
        for rate, flags in ((8000, 0x14), (44100, 0x14), (48000, 0x04)):
            with self.subTest(rate=rate):
                track = express(rate, flags=flags)
                data = b''.join(track.samples)
                raw, src = self.root / 'lbr.dts', self.root / 'lbr.dtshd'
                raw.write_bytes(data)
                first = 2 * track.ticks - 507
                src.write_bytes(wrap(data, len(track.samples), rate, track.ticks, core_size=0, delay=first)[0])
                coded = self.compare_output('decode', 'dts-express', raw, src)
                self.compare_output('pack', 'dts-hd-2ch', raw, src)
                if args.cli:
                    # Rendering can turn negative zero into positive zero.
                    # Check actual sample values against the decoded voices,
                    # then require byte equality for full and ranged renders.
                    wave = self.root / 'lbr.wav'
                    self.invoke(args.cli, 'render', raw, '--dts-native-express', '--target', '2.0',
                                '--overwrite', '-o', wave)
                    whole = clip(wav_payload(wave), first, first + 1001, 2)
                    samples = array('f', whole)
                    self.assertTrue(all(any(samples[c::2]) for c in (0, 1)))
                    self.assertTrue(samples == array('f', clip(coded, first, first + 1001, 2)))
                    self.check_render(src, (), whole)

    def test_mixed_rates(self):
        # AUPR-HDR uses the maximum clock, while the primary asset sets the
        # mix output. Switching to a multi-programme directory is invalid.
        cores = hd(self.root / 'core-varying.dts').samples
        ma = xll_parts(hd(self.root / 'ma-96000.dts').samples, buffered=False)
        units = [mix_au(pair, (None, Direct(61)), masks=(3,), rates=(48000, 96000))
                 for pair in zip(cores, ma)]
        raw, src, pcm = self.root / 'voices.dts', self.root / 'voices.dtshd', self.root / 'voices.f32'
        raw.write_bytes(b''.join(units))
        src.write_bytes(wrap(raw.read_bytes(), 3, 96000, 1024, core_size=0)[0])
        self.invoke(args.streams, 'decode', 'dts-mix', raw, pcm, '--presentation', '0')
        if args.cli:
            track, = self.invoke(args.cli, 'tracks', src)
            self.assertEqual((track['sample_rate'], track['container_sample_rate']), (48000, 96000))
            self.assertEqual((track['dts_profile_option'], track['presentation']), ('--dts-native-mix', 0))
            expected = clip(pcm.read_bytes(), 269, 769, 2)
            self.check_render(src, (), expected)
            self.check_render(src, ('--dts-native-mix', '--presentation', '0'), expected)
        units[-1] = mix_au((cores[-1], ma[-1]), (None, Direct(61)), rates=(48000, 96000))
        src.write_bytes(wrap(b''.join(units), 3, 96000, 1024, core_size=0)[0])
        commands = [(args.streams, 'inspect', 'dts', src)]
        if args.cli:
            commands.append((args.cli, 'inspect', src))
        for cmd in commands:
            self.assertEqual(subprocess.run(cmd, capture_output=True).returncode, 1)

    def test_invalid_file(self):
        src, dst = self.root / 'bad.dtshd', self.root / 'bad.wav'
        good, base = wrap(self.core)
        short, pos = wrap(self.short, core_size=191)
        bad_pad = bytearray(short)
        bad_pad[pos + len(self.short)] = 1
        streams = [(args.streams, 'inspect', 'dts', src), (args.streams, 'decode', 'dts-core', src, dst),
                   (args.streams, 'pack', 'dts', src, dst)]
        readers = [(args.cli, 'inspect', src, '--dts-native-core'),
                   (args.cli, 'render', src, '--dts-native-core', '--target', '2.0', '-o', dst)] if args.cli else []
        aupr = good.index(b'AUPR-HDR')
        for case, data in (('missing timing', good[:aupr] + good[aupr + 40:]),
                           ('duplicate timing', good + good[aupr:aupr + 40]),
                           ('missing second timing', good[:28] + b'\x02' + good[29:]),
                           ('short trailer', good[:-1]), ('overflow', good + pack('>8sQ', b'OVERFLOW', 2**64 - 1)),
                           ('duplicate', good + chunk(b'STRMDATA', self.core)), ('nonzero pad', bad_pad),
                           ('extra padding', wrap(self.core + bytes(4))[0]),
                           ('outside window', wrap(self.core, length=2536)[0]),
                           ('extra AU', wrap(self.core, count=5)[0]), ('missing AU', wrap(self.core, count=7)[0]),
                           ('duration', wrap(self.core, block=1024)[0])):
            src.write_bytes(data)
            for cmd in streams + readers:
                with self.subTest(case=case, command=cmd[1]):
                    p = subprocess.run(cmd, text=True, capture_output=True)
                    self.assertEqual(p.returncode, 1, p.stderr)
                    self.assertFalse(dst.exists())
                    self.assertFalse(dst.with_suffix('.wav.jsonl').exists())
                    if cmd[0] == args.streams and case in ('extra AU', 'missing AU'):
                        expected = base + (5 if case == 'extra AU' else 6) * 192
                        self.assertRegex(p.stderr, fr'byte {expected}:')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
