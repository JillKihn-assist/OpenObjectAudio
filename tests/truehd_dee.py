# SPDX-License-Identifier: Apache-2.0
"""Offline comparison with local oadec synthetic scene fixtures (9592dc1).

python3 -B tests/truehd_dee.py build authored-scene.mlp [authored-scene-trims.thd] [--reference PATH]
The independent reference receives INPUT and PRESENTATION and writes interleaved s24le to stdout.
"""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


# Input SHA-256 -> encoder, valid frames, stereo centre trim in dB, PCM SHA-256s.
# truehd 0.9.0 (truehdd e004cb7965c6d8ac79a3a59484650f8f789291d9), presentations
# 0..3 in interleaved s24le file order: stereo, 5.1, 7.1 (rear before side), LFE + Obj1..11.
SCENES = {
    'd782d604093578e8c73a190e37ef7a6f7a4b5b7421cfaa274f9bfd406b026061': ('5.2.1', 96000, 0, (
        '5756ab124d150d777135346104e6cb5c231fe6985d00f499f09c44b4d262531c',
        'bd18c2a15ce434af2a4dac53ecf95039b87dda50b21b2045c539e2b15d26db24',
        '2a6980cc6690f9e72771e9fa17918bbdd153cd8c77b10b5936491ec8645dba51',
        'ed591b7929afcb2c9174ba75e9a1518640cf7f4ea059930ecf5c9dad7ae755ea',
    )),
    '46e8dd55f22002e9022db89c3c936cbe5e0c4385027c53e6cd0a7f7f0c82ba7d': ('6.5.4', 96256, -3, (
        '156772251e1fc10f00d45e9af38431a91df170943762396414353eec7387717c',
        'b998f6c10a54f8de3760e25ffafc4df6fcf75289e9d255dce5590a07aec02aae',
        'dd5018b57f6be09ab02d3adf9f2f88e69941950a3d1d8c1c7d22bc4a5d8d94bd',
        'f427103c0cc1e4152460cc2183191ccba7788f519c477835e7f964f93ab64c30',
    )),
}
CLICKS = [24000, 48000, 72000]


def tone(samples, hz):
    # In-phase projection over 100 ms, an integer number of periods for each tone.
    return 2 / 4800 * sum(x * math.sin(math.tau * hz * i / 48000) for i, x in enumerate(samples))


def sample(raw, frame, channel):
    pos = (frame * 12 + channel) * 3
    return int.from_bytes(raw[pos:pos+3], 'little', signed=True) / 2**23


class DeeScene(unittest.TestCase):
    def test_scenes(self):
        for path in args.inputs:
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            self.assertIn(digest, SCENES, f'unknown fixture: {path}')
            version, frames, trim, hashes = SCENES[digest]
            with self.subTest(encoder=version), tempfile.TemporaryDirectory() as tmp:
                records = subprocess.check_output([args.build / 'ooa_truehd_probe', '--embedded-oamd', path])
                records = [json.loads(line) for line in records.splitlines()]
                self.assertEqual(records[-1]['access_units'], (frames + 39) // 40)
                packets = [(r['output_sample'], r['sample_offset']) for r in records
                           if r['type'] == 'embedded_oamd']
                self.assertEqual(packets, [(t // 40 * 40, None) for t in range(0, frames, 1536)])
                tmp = Path(tmp)
                for index, channels in enumerate((2, 6, 8)):
                    self.decode(path, tmp, frames, index, channels, hashes[index])
                source = self.decode(path, tmp, frames, 3, 12, hashes[3])
                self.check_scene(path, tmp, frames, trim, source)

    def decode(self, path, tmp, frames, index, channels, digest):
        out = tmp / f'{index}.s24le'
        subprocess.run([args.build / 'ooa_truehd_decode', '--presentation', str(index), path, out],
                       check=True)
        actual = out.read_bytes()
        self.assertEqual(len(actual), frames * channels * 3)
        if args.reference:
            expected = subprocess.check_output([args.reference, path, str(index)])
            if index == 2:
                # The reference emits side before rear. The file tools emit rear before side.
                expected = b''.join(front + rear + side for front, side, rear in
                                    struct.iter_unpack('12s6s6s', expected))
            self.assertEqual(hashlib.sha256(expected).hexdigest(), digest, f'reference {index}')
            self.assertTrue(actual == expected, f'presentation {index} differs from reference')
        else:
            self.assertEqual(hashlib.sha256(actual).hexdigest(), digest, f'presentation {index}')
        if index < 3:
            layout = ('stereo', '5.1(side)', '7.1')[index]
            ffmpeg = subprocess.check_output([args.ffmpeg, '-v', 'error', '-xerror', '-nostdin',
                                              '-f', 'truehd', '-downmix', layout, '-i', path,
                                              '-bitexact', '-f', 's24le', 'pipe:1'])
            self.assertTrue(actual == ffmpeg, f'{layout} differs from FFmpeg')
        return actual

    def check_seek(self, path, tmp, frames, pcm, target, stride, *profile):
        # DEE 6.5.4 changes the matrix at 48440 and ends in a short AU.
        # Cross that update, read the clicks in reverse, then resume inside the AU.
        cuts = [(frames - 41, 41), (48439, 42)]
        cuts.extend((t - 1, 3) for t in reversed(CLICKS))
        cuts.append((48441, 80))
        ranges, out = tmp / 'ranges.tsv', tmp / f'{target}-excerpts.f32le'
        ranges.write_text(''.join(f'{t}\t{n}\n' for t, n in cuts), encoding='ascii')
        result = subprocess.check_output([args.build / 'ooa_truehd_seek', '--assume-au-offset',
                                          '--target', target, *profile, '--ranges', ranges, '--interval', '4800',
                                          path, out])
        self.assertLess(json.loads(result)['preroll_frames'], len(cuts) * 4800)
        expected = b''.join(pcm[t*stride:(t+n)*stride] for t, n in cuts)
        self.assertEqual(out.read_bytes(), expected)

    def check_scene(self, path, tmp, frames, trim, source):
        render = [args.build / 'ooa_truehd_render', '--assume-au-offset']
        speakers = tmp / 'speakers.f32le'
        subprocess.run([*render, '--target', '7.1.4', path, speakers], check=True)
        room = speakers.read_bytes()
        self.assertEqual(len(room), frames * 48)
        self.check_seek(path, tmp, frames, room, '7.1.4', 48)
        # The isolated front-right tone starts a 1536-sample ramp at sample zero.
        for i in range(1536):
            right = struct.unpack_from('<f', room, i * 48 + 4)[0]
            self.assertAlmostEqual(right, sample(source, i, 3) * (i + 1) / 1537, delta=1e-7)
        self.assertEqual([i for i in range(frames) if sample(source, i, 6) > .05], CLICKS)
        self.assertEqual([i for i, row in enumerate(struct.iter_unpack('<12f', room)) if row[2] > .05],
                         CLICKS)

        # Static points feed FL, FR, the rear pair and the four heights. The
        # moving tone starts on the left, crosses the centre and ends on the right.
        for start, dominant in ((4800, 4), (62400, None), (86400, 5)):
            columns = list(zip(*struct.iter_unpack('<12f', room[start*48:(start+4800)*48])))
            for slot, hz, outputs in ((1, 440, (0,)), (3, 660, (1,)), (4, 1760, (6, 7)),
                                      (5, 880, (8, 9, 10, 11)), (2, 1320, (4, 5))):
                level = tone((sample(source, i, slot) for i in range(start, start + 4800)), hz)
                self.assertGreater(level, .02, f'Obj{slot} missing {hz} Hz')
                gains = [tone(columns[ch], hz) / level for ch in outputs]
                if slot == 2 and dominant is not None:
                    near, far = gains if dominant == 4 else reversed(gains)
                    self.assertGreater(near, 2 * abs(far))
                    self.assertAlmostEqual(math.hypot(*gains), 1, delta=.02)
                else:
                    for gain in gains:
                        self.assertAlmostEqual(gain, 1 / math.sqrt(len(outputs)), delta=.001)

        # The impulses fall on zero crossings of all five tones. Check the room
        # profile's stereo trim independently of its left/right balance.
        stereo = tmp / 'stereo.f32le'
        subprocess.run([*render, '--target', '2.0', '--profile', 'ooa-room-v1', path, stereo], check=True)
        audio = stereo.read_bytes()
        self.assertEqual(len(audio), frames * 8)
        self.check_seek(path, tmp, frames, audio, '2.0', 8, '--profile', 'ooa-room-v1')
        for frame in CLICKS:
            left, right = struct.unpack_from('<2f', audio, frame * 8)
            gain = math.hypot(left, right) / sample(source, frame, 6)
            self.assertAlmostEqual(gain, 10**(trim / 20), delta=.005)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('inputs', nargs='+', type=Path)
    parser.add_argument('--reference')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    unittest.main(argv=[__file__])
