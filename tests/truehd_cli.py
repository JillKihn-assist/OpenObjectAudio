# SPDX-License-Identifier: Apache-2.0
"""TrueHD file CLI: selected programme, inspect clock and paired WAVE/JSONL exports."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, mkv_audio, wav_payload
from truehd_containers import access_units, matroska, mp4
from truehd_eight import surround
from truehd_fourth import THREE, evolution, fourth
from truehd_render import FRAME_BYTES_51, RenderCase, points, timeline


class TruehdCliTests(RenderCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.wav = self.root / 'out.wav'
        self.sidecar = self.root / 'out.wav.jsonl'
        self.raw = timeline()
        self.units = access_units(self.raw)

    def source(self, name, data):
        path = self.root / name
        path.write_bytes(data)
        return path

    def invoke(self, command, source, *options, error=False):
        args = [self.cli, command, source, *options]
        export = command in ('render', 'decode')
        if export:
            args.extend(['--output', self.wav])
        if error:
            before = {p: p.read_bytes() for p in self.root.iterdir()}
        call = subprocess.run(args, capture_output=True, text=True)
        if error:
            self.assertEqual(call.returncode, 1, call.stderr)
            self.assertEqual({p: p.read_bytes() for p in self.root.iterdir()}, before)
            return
        self.assertEqual(call.returncode, 0, call.stderr)
        text = self.sidecar.read_text(encoding='utf-8') if export else call.stdout
        return [json.loads(line) for line in text.splitlines()]

    def check_wave(self, rows, channels, expected):
        data = self.wav.read_bytes()
        fmt = data.index(b'fmt ') + 8
        tag, count, rate, _, stride, bits = struct.unpack_from('<HHIIHH', data, fmt)
        mask = 0
        if tag == 0xfffe:
            mask, tag = struct.unpack_from('<II', data, fmt + 20)
        self.assertEqual((tag, count, rate, stride, bits), (3, channels, 48000, 4 * channels, 32))
        if channels in (3, 8):
            # Source slots and OOA's side-before-rear 7.1 order have no WAVE mask.
            self.assertEqual(mask, 0)
        segment, = [row for row in rows if row['type'] == 'segment']
        self.assertEqual((segment['channels'], segment['rate'], segment['wave_mask']), (count, rate, mask))
        self.assertEqual(wav_payload(self.wav), expected)
        self.assertEqual((rows[-1]['type'], rows[-1]['exported_samples']), ('end', len(expected) // stride))

    def test_inspect_timeline(self):
        eac3 = Path(__file__).with_name('c_api_room.ec3').read_bytes()
        tracks = [mkv_audio(), mkv_audio(b'A_TRUEHD', channels=8)]
        source = self.source('mixed.mkv', matroska_tracks(tracks, [(1, 0, eac3, 0), (2, 0, self.raw, 0)]))
        tracks = self.invoke('tracks', source)
        self.assertEqual([(r['stream'], r['codec'], r['codec_supported']) for r in tracks],
                         [(0, 'eac3', True), (1, 'truehd', True)])
        self.invoke('inspect', source, error=True)
        programmes = self.invoke('programmes', source, '--stream', '1')
        self.assertEqual([(p['presentation'], p['substream_mask']) for p in programmes],
                         [(0, 1), (1, 2), (2, 4), (3, 8)])
        rows = self.invoke('inspect', source, '--stream', '1')
        self.assertEqual(rows[0]['stream'], 1)
        frames = [r for r in rows if r['type'] == 'frame']
        self.assertEqual((rows[-1]['type'], rows[-1]['frames'], len(frames)), ('end', 9, 9))
        offset = 0
        for i, (row, unit) in enumerate(zip(frames, self.units)):
            self.assertEqual((row['output_sample'], row['source_byte_offset']), (65520 + 40 * i, offset))
            self.assertEqual((row['frames'], row['channels'], row['presentation'], row['substream_mask']),
                             (33 if i == 8 else 40, 3, 3, 8))
            self.assertEqual(row['oamd_bytes'], {0: 11, 2: 10}.get(i, 0))
            self.assertEqual(row['sample_offset'], 7 if i in (0, 2) else None)
            offset += len(unit)

    def test_decode_selected_track(self):
        audio = mkv_audio(b'A_TRUEHD', channels=8)
        blocks = [(1, 0, surround(), 0), (2, 0, self.units[:6], -2_000_000, 'ebml', 5),
                  (2, 5, b''.join(self.units[6:]), 0)]
        source = self.source('tracks.mkv', matroska_tracks([audio, audio], blocks))
        self.invoke('decode', source, '--scene', '--stream', '2', error=True)
        rows = self.invoke('decode', source, '--scene', '--stream', '1')
        signals = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(96, 353))
        self.check_wave(rows, 3, signals)
        rows = self.invoke('decode', source, '--base', '--stream', '0', '--overwrite')
        self.check_wave(rows, 8, struct.pack('<8f', *(i / 2**23 for i in range(10, 81, 10))) * 40)

    def test_render_and_publish(self):
        raw = self.source('input.thd', self.raw)
        edited = self.source('edit.mp4', mp4((self.units, 90000, 72, 264)))
        broken = self.source('short.thd', self.raw[:-1])
        options = ('--target', '5.1')
        reference = self.render(self.raw)
        self.invoke('render', broken, *options, error=True)
        self.check_wave(self.invoke('render', raw, *options), 6, reference)
        self.invoke('render', edited, *options, error=True)
        self.invoke('render', broken, *options, '--overwrite', error=True)
        rows = self.invoke('render', edited, *options, '--overwrite')
        self.check_wave(rows, 6, reference[72*FRAME_BYTES_51:336*FRAME_BYTES_51])

    def test_assume_au_offset(self):
        extra = evolution(points('L', snap=True), None)
        unit = fourth(THREE, 0, values=(64, -96, 32), steps=(14,) * 3, extra=extra)
        raw = self.source('untimed.thd', unit)
        self.invoke('render', raw, '--target', '5.1', error=True)
        rows = self.invoke('render', raw, '--target', '5.1', '--assume-au-offset')
        self.assertTrue(rows[0]['assume_au_offset'])
        self.check_wave(rows, 6, struct.pack('<6f', -96/512, 0, 0, 0, 0, 0) * 40)

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_binaural_discard_padding(self):
        data = matroska((0, self.units[:6], 2_000_000, 'xiph', 5), (5, b''.join(self.units[6:]), 0))
        rows = self.invoke('render', self.source('gap.mkv', data), '--target', 'binaural')
        self.assertEqual((rows[0]['native_profile'], rows[0]['binaural_filters']), (1, 'oar-ambient'))
        reference = self.render(self.raw, 'binaural')
        self.check_wave(rows, 2, reference[:144*8] + reference[240*8:])
        rows = self.invoke('render', self.root / 'gap.mkv', '--target', 'binaural', '--overwrite',
                           '--binaural-filters', 'oar-direct', '--native-profile', 'ooa-room-v1')
        self.assertEqual((rows[0]['native_profile'], rows[0]['binaural_filters']), (2, 'oar-direct'))


if __name__ == '__main__':
    TruehdCliTests.cli = sys.argv.pop(1)
    TruehdCliTests.exe = sys.argv.pop(1)
    if '--binaural' in sys.argv:
        sys.argv.remove('--binaural')
    unittest.main()
