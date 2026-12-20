# SPDX-License-Identifier: Apache-2.0
"""AC-4 SIMPLE spectral noise fill checked against explicit spectra and direct IMDCT."""
import math
import struct
import sys
import unittest
from zipfile import ZipFile

import ac4_mono_cli as mono
from ac4_mp4 import bits
from ac4_rate_cli import packet
import ac4_stereo_cli as stereo
import ac4_switch_cli as switching


def float32(value):
    return struct.unpack('f', struct.pack('f', value))[0]


def noise_table(archive):
    # TS 103 190-1 table C.10. Read the original attachment directly.
    with ZipFile(archive) as z:
        source = z.read('ts_103190_tables.c').decode('ascii')
    array = source.split('RANDOM_NOISE_TABLE[256] = {', 1)[1].split('}', 1)[0]
    return [float32(float(v.strip()[:-1])) for v in array.split(',') if v.strip()]


def triangular(n):
    return n * (n + 1) // 2


def noise(seq, draw):
    # §§5.1.4.2 and 5.2.8.3. Index each draw directly. A run of 255
    # advances the main index by 1 + sum(1..254). The difference between
    # the state and main indices grows by 255*r on completing run r
    # (one-based), and by r+1 per step during the next partial run.
    runs, step = divmod(255 * (seq % 256) + draw, 255)
    main = runs * (1 + triangular(254)) + triangular(step)
    state = main + 1 + 255 * triangular(runs) + (runs + 1) * step
    return float32(TABLE[main % 256] + TABLE[state % 256])


def band(seq, first, draw, gain, width=4):
    return [(first + i, gain * noise(seq, draw + i)) for i in range(width)]


# Tables 39–42. Book 0 covers bands 0, 6 and 7. Book 1 codes the two
# pulses in bands 1 and 5, with three zero quads between them. Scale
# factors 112 and 108 give X[7]=8, X[21]=4 and reference RMS 4 and 2.
LONG = [(0, 2), (1, 1), (8, 6), (0, 4), (0, 5), (1, 4), (4, 5), (0, 4), (1, 5),
        (0b01100, 5), (1, 1), (1, 1), (1, 1), (0b01110, 5), (112, 8), (0b000100, 6)]
ESCAPE = (0b0011, 4)
# Table A.13. Deltas -2, +2, escape, -1, 0, -15 in empty-band order.
FILLED = bits(LONG + [(1, 1), (0b110, 3), (0b000110, 6), ESCAPE, (0b111, 3), (0b0110, 4), (0, 8)])


def long_block(seq):
    # An escape consumes neither a draw nor a change in level.
    lines = [(7, 8), (21, 4)] + band(seq, 0, 0, 2) + band(seq, 8, 4, 8)
    lines += band(seq, 16, 8, 4 * math.sqrt(2)) + band(seq, 24, 12, 2)
    return mono.N, lines + band(seq, 28, 16, 2 ** -6.5)


def short_blocks(seq):
    # Sixteen grouped 128-point windows. One pulse of 4 per window gives
    # RMS 2. Delta -2 then four zero deltas yield 384 unit-level draws,
    # crossing the 255-step boundary inside the fourth noise band.
    info = [(0, 2), (0, 1), (0, 2), (0, 2), (6, 4), (0x7fff, 15)]
    sections = [(1, 4), (0, 3), (0, 4), (4, 3)]
    audio = bits(info + sections + [(0b01100, 5)] * 16 + [(108, 8), (1, 1), (0b110, 3)]
                 + [(0b0110, 4)] * 4)
    blocks = []
    for w in range(16):
        lines = [(3, 4)]
        for b in range(4):
            lines += band(seq, 4 + 4*b, 64*b + 4*w, 1)
        blocks.append((128, lines + band(seq, 20, 256 + 8*w, 1, 8)))
    return audio, blocks


def two_groups(seq):
    # Two pairs of 512-point windows. The only pulse occurs in the first
    # window of group 1, band 1. Its power 64/8 seeds group 0. Deltas
    # (-2, escape, +4), (0, +1) carry the level across the group boundary.
    info = [(0, 2), (0, 1), (2, 2), (2, 2), (3, 6), (0b101, 3)]
    sections = [(0, 4), (2, 3), (1, 4), (2, 3)]
    quads = [(1, 1), (1, 1), (0b01100, 5), (1, 1), (1, 1), (1, 1)]
    audio = bits(info + sections + quads + [(112, 8), (1, 1), (0b110, 3), ESCAPE,
                                           (0b000111, 6), (0b0110, 4), (0b0111, 4)])
    root = math.sqrt(2)
    first = [band(seq, 0, i, root) + band(seq, 8, 8+i, 4*root) for i in (0, 4)]
    second = [band(seq, 0, 16+i, 4*root) + band(seq, 8, 24+i, 4) for i in (0, 4)]
    second[0].append((7, 8))
    return audio, [(512, lines) for lines in first + second]


class NoiseFill(unittest.TestCase):
    run_file = mono.Mono.run_file
    check = switching.Switching.check  # Direct cosine sum, overlap and two-frame preroll.

    def test_grouping_and_counter(self):
        short, windows = short_blocks(255)
        grouped, pairs = two_groups(256)
        data = [FILLED, short, grouped, FILLED, bits(LONG + [(0, 1)])]
        frames = [packet(13, seq, False, audio) for seq, audio in enumerate(data, 254)]
        blocks = [long_block(254)] + windows + pairs + [long_block(257), (mono.N, [(7, 8), (21, 4)])]
        self.check(frames, [blocks])

    def test_tracks_before_stereo_matrix(self):
        # §§5.1.1 and 6.2.6.2. Each sf_data is one ASF input, seeded by
        # the frame counter. Two distinct reference levels and deltas
        # produce amplitude 2 in opposite bands before M/S processing.
        left = [(1, 4), (1, 5), (0b01100, 5), (1, 1), (112, 8), (1, 1), (0b110, 3)]
        right = [(1, 4), (1, 5), (1, 1), (0b01110, 5), (108, 8), (1, 1), (0b0110, 4)]
        direct = [(0, 1)] + [(0, 1), (1, 1), (2, 6)] * 2
        ms = [(1, 1), (1, 1), (2, 6), (2, 2)]
        frames, channels = [], [[], []]
        for seq, header in ((1019, direct), (1020, ms), (1, ms)):
            frames.append(stereo.frame(seq, bits([(0, 2)] + header + left + right), sync=seq != 1020))
            x = [(3, 8)] + band(seq, 4, 0, 2)
            y = [(5, 4)] + band(seq, 0, 0, 2)
            channels[0].append((mono.N, x if header == direct else x + y))
            channels[1].append((mono.N, y if header == direct else x + [(k, -v) for k, v in y]))
        self.check(frames, channels)

    def test_escape_and_audio_boundary(self):
        off = packet(13, 1, False, bits(LONG + [(0, 1)]))
        skipped = packet(13, 1, False, bits(LONG + [(1, 1)] + [ESCAPE] * 6))
        self.assertEqual(self.run_file(skipped)[1], self.run_file(off)[1])
        # Four bits of the last eight-bit delta remain. Metadata starts
        # with 1011 and could complete a different valid Huffman word.
        self.run_file(off + packet(13, 2, False, FILLED[:-1]), reject=True)

    def test_float32_overflow(self):
        # Sixteen ungrouped 128-point windows, nine bands each. X[3]=8
        # sets RMS 4, then each +4 delta quadruples the amplitude. The
        # first eight windows contribute to PCM in this access unit.
        info = [(0, 2), (0, 1), (0, 2), (0, 2), (9, 4), (0, 15)]
        sections = [(1, 4), (0, 3), (0, 4), (7, 3), (0, 3)] + [(0, 4), (7, 3), (1, 3)] * 15
        start = info + sections + [(0b01100, 5), (112, 8), (1, 1)]

        def rising(count):
            deltas = [(0b000111, 6)] * count + [ESCAPE] * (16 * 9 - 1 - count)
            return packet(13, 1, False, bits(start + deltas))

        # 2^122 still fits the PCM output. At 2^142, even the normalized
        # and windowed cosine sum exceeds float32 range in this frame.
        _, pcm = self.run_file(rising(60))
        samples = struct.unpack(f'<{mono.N}f', pcm)
        self.assertTrue(all(map(math.isfinite, samples)))
        self.assertGreater(max(map(abs, samples)), 2 ** 100)
        self.run_file(rising(70), reject=True)


if __name__ == '__main__':
    mono.TOOL = sys.argv.pop(1)
    TABLE = noise_table(sys.argv.pop(1))
    unittest.main()
