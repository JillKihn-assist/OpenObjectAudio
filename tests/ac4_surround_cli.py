# SPDX-License-Identifier: Apache-2.0
"""AC-4 Part 1 SIMPLE surround. Original bitstreams and hand-derived spectra."""
import struct
import sys
import unittest

import ac4_mono_cli as mono
from ac4_mp4 import bits, movie
import ac4_rate_cli as rates
import ac4_switch_cli as switching
from coded_mp4_fixture import MovieTest

SPEAKERS = {3: ('L', 'R', 'C', 'Ls', 'Rs'), 4: ('L', 'R', 'C', 'Ls', 'Rs', 'LFE')}


def coded_audio(mode, config, index=13, *, cross=False):
    # TS 103 190-1 tables 35–42, 99–106 and Annex A. The first sf_data
    # of 5.1 carries LFE (bin 0). Full-range tracks excite bins 1–5 in
    # bitstream order. Each coded spectrum has just one nonzero quad.
    n = mono.N if index == 13 else rates.LENGTHS[index]
    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    info = [transform, (2, 6)]

    def pulse(k, bands=2):
        words = [(1, 1)] * bands
        words[k // 4] = ((0b01111, 0b01110, 0b01010, 0b01100, 0b01000, 0b01110)[k], 5)
        scale = (120, 112, 108, 116, 104, 100)[k]
        return [(1, 4), (bands - 1, 3 if n <= 512 else 5)] + words + [(scale, 8), (0, 1)]

    # Tables 24–32 and 47–48. Prediction gains +0.2 and -0.5 are
    # transmitted once per pair of bands. M/S can select just band 0.
    ms = [(2, 2)]
    plus = [(3, 2), (1, 1), (0b0101, 4)]
    minus = [(3, 2), (1, 1), (0b000011, 6)]
    triple = info + [(9, 4)] + plus + ms + pulse(1) + pulse(2) + pulse(3)
    if mode == 2:
        # 3.0 has explicit spec_frontend bits in stereo_data().
        pair = [(0, 1)] + ([(0, 1)] + info) * 2 + pulse(1) + pulse(2)
        return bits([(0, 1), (config, 1)] + (triple if config else pair + [(0, 1)] + info + pulse(3)))

    header = [(0, 3)]
    if mode == 4:
        header += [(1, 3 if n >= 1536 else 2)] + pulse(0, 1)
    header += [(config, 2)]
    if config == 0:
        # two_channel_data() omits the frontend bits. First pair uses
        # different max_sfb values. Second pair uses band-selective M/S.
        body = [(int(cross), 1), (0, 1), transform, (1, 6)] + info + pulse(1, 1) + pulse(2)
        body += [(1, 1)] + info + [(1, 2), (0b10, 2)] + pulse(3) + pulse(4)
        body += [(0, 1)] + info + pulse(5)
    elif config == 1:
        body = triple + [(1, 1)] + info + ms + pulse(4) + pulse(5)
    elif config == 2:
        body = info + ms + [(0, 2)] + plus + ms + pulse(1) + pulse(2) + pulse(3) + pulse(4)
        body += [(0, 1)] + info + pulse(5)
    else:
        body = info + [(5, 4)] + ms + plus + ms + ms + minus
        body += pulse(1) + pulse(2) + pulse(3) + pulse(4) + pulse(5)
    return bits(header + body)


def frame(mode, seq, config=0, *, sync=True, metadata=b'\xc0\x01\x00', index=13,
          rate=48000, audio=None, compat=1):
    # Single presentation, md_compat 1 (up to 5.1), no extensions.
    # Tables 5, 7, 9, 14, 16, 86 and 88.
    if audio is None:
        audio = coded_audio(mode, config, index)
    payload = struct.pack('>H', 2 * len(audio)) + audio + metadata
    fs = int(rate == 48000)
    toc = [(0, 2), (seq, 10), (0, 1), (fs, 1), (index, 4), (int(sync), 1), (1, 1), (0, 1),
           (1, 1), (0, 1), (compat, 3), (0, 1)]
    if index <= 4 or 7 <= index <= 9:
        toc += [(0, 1)]
    toc += [(0, 10), (0b1010 + mode, 4), (0, fs + 2), (int(sync), 1),
            (0, 4), (1, 2), (1, 1), (len(payload), 11)]
    raw = bits(toc) + payload
    return b'\xac\x40' + struct.pack('>H', len(raw)) + raw


def program(mode, index=13, rate=48000):
    # Configuration changes within one presentation, with both I and P frames.
    return [frame(mode, 0, index=index, rate=rate),
            frame(mode, 1, index=index, rate=rate, sync=False, audio=coded_audio(mode, 0, index, cross=True)),
            frame(mode, 2, 1, index=index, rate=rate),
            frame(mode, 3, 2, index=index, rate=rate, sync=False),
            frame(mode, 4, 3, index=index, rate=rate)]


# Rows in PCM order, columns in coded bin order (1 to 5). The five
# individual sf_data values are +8, -4, +16, -2 and +1. Each row below
# gives the *resulting* coefficients, with no matrix code in the oracle.
SPECTRA = (
    # Table 180, 2ch_mode 0 and 1. Only bin 3 is shared in the second pair.
    ((8, 0, 0, 0, 0), (0, -4, 0, 0, 0), (0, 0, 0, 0, 1), (0, 0, 16, 0, 0), (0, 0, 16, -2, 0)),
    ((8, 0, 0, 0, 0), (0, 0, 16, 0, 0), (0, 0, 0, 0, 1), (0, -4, 0, 0, 0), (0, 0, 16, -2, 0)),
    # Table 178 selector 9. L = -I0 + I1 + 1.2 I2. Surround pair in M/S.
    ((-8, -4, 19.2, 0, 0), (0, 4, 12.8, 0, 0), (8, -4, 19.2, 0, 0),
     (0, 0, 0, -2, 1), (0, 0, 0, -2, -1)),
    # §5.3.3.4. Four-channel transform + directly coded C.
    ((9.6, -4.8, 16, 0, 0), (8, 4, 0, -2, 0), (0, 0, 0, 0, 1),
     (6.4, -3.2, -16, 0, 0), (8, 4, 0, 2, 0)),
    # Table 179 selector 5. R = 0.4 I0 + 0.5 I1 - 0.5 I2 + I3 - I4.
    ((9.6, 4, 16, -2, 1), (3.2, -2, -8, -2, -1), (0, -4, 16, 0, 0),
     (9.6, 4, 16, 2, -1), (9.6, -6, -24, 2, 1)),
)


def check_pcm(test, mode, index, pcm):
    # Direct cosine summation on one absolute time axis per speaker.
    # §6.2.6.3 keeps the LFE track out of every matrix.
    n = mono.N if index == 13 else rates.LENGTHS[index]
    edges = [i*n if index == 13 else i*rates.TICKS[index] // 5 for i in range(6)]
    count = len(SPEAKERS[mode])
    test.assertEqual(len(pcm), count * edges[-1])
    for ch, speaker in enumerate(SPEAKERS[mode]):
        blocks = []
        for frame_spectra in SPECTRA:
            lines = ([(0, 32)] if speaker == 'LFE' else
                     [(k, x) for k, x in enumerate(frame_spectra[ch], 1) if x])
            blocks.append((n, lines))
        signal = switching.reference(blocks, full=n)
        if index == 13:
            for i, (actual, expected) in enumerate(zip(pcm[ch::count], signal)):
                test.assertAlmostEqual(actual, expected, delta=2e-8, msg=f'{speaker} sample {i}')
        else:
            # Probe throughout each AU and around every boundary, including
            # the filter's final lookahead. Clock starts at phase zero.
            ratio = 5*n / rates.TICKS[index]
            probes = set(range(0, edges[-1], 61))
            for edge in edges:
                probes.update(range(max(0, edge - 4), min(edges[-1], edge + 4)))
            for i in sorted(probes):
                expected = rates.filtered_at(signal, i * ratio, 48000 * ratio)
                test.assertAlmostEqual(pcm[i*count+ch], expected, delta=5e-8, msg=f'{speaker} sample {i}')


class Surround(MovieTest):
    run_file = mono.Mono.run_file
    format_name = 'ac4-toc'

    def test_configurations_and_overlap(self):
        for mode, rate in ((3, 44100), (4, 48000)):
            with self.subTest(mode=mode, rate=rate):
                packets = program(mode, rate=rate)
                raw = b''.join(packets)
                count = len(SPEAKERS[mode])
                summary, pcm = self.run_file(raw)
                self.assertEqual((summary['profile'], summary['stage'], summary['channels'], summary['speakers']),
                                 ('ac4_surround_asf', 'imdct', count, list(SPEAKERS[mode])))
                self.assertEqual((summary['sample_rate'], summary['frames'], summary['access_units']),
                                 (rate, 5*mono.N, 5))
                check_pcm(self, mode, 13, struct.unpack(f'<{5*mono.N*count}f', pcm))
                self.assertEqual(self.run_file(raw, '--preroll', '2')[1], pcm[2*mono.N*count*4:])
                # Annex E. The ac-4 sample entry carries an advisory stereo
                # width. The actual output follows the Part 1 substream.
                dsi = bits([(0, 10), (int(rate == 48000), 1), (13, 4), (1, 9), (1, 1),
                            (0, 10), (1, 3), (0, 18), (mode, 5), (0, 6)])
                for start in (None, 2**36 + 7):
                    data, _ = movie([p[4:] for p in packets], [mono.N]*5, scale=rate, dsi=dsi,
                                    start=start, sync=[True, False, True, False, True])
                    self.assertEqual(self.run_file(data, '--coded-stream', '1'), (summary, pcm))

    def test_resampling_and_splice(self):
        # Lengths 1536, 768 and 384 exercise both LFE max_sfb widths and
        # both section length widths. Sequence 0 resets overlap and filter.
        for index in (3, 9, 12):
            with self.subTest(index=index):
                raw = b''.join(program(4, index))
                summary, pcm = self.run_file(raw)
                samples = rates.TICKS[index]
                self.assertEqual((summary['frames'], summary['channels']), (samples, 6))
                check_pcm(self, 4, index, struct.unpack(f'<{samples*6}f', pcm))
                self.assertEqual(self.run_file(raw * 2)[1], pcm * 2)

    def test_independent_window_sequences(self):
        # Table 180, 2ch_mode 1. L and Ls have independent switching
        # patterns. R and Rs share an M/S transform. C changes separately,
        # while sf_info_lfe fixes the LFE to one long window throughout.
        s = switching
        packets, channels = [], [[] for _ in SPEAKERS[4]]
        for seq, (left, ls, pair, centre) in enumerate([
            (s.DOWN, s.UP, s.ACROSS, s.SHORT),
            (s.UP, s.ACROSS, s.SHORT, s.DOWN),
            (s.LONG, s.LONG, s.LONG, s.LONG),
        ]):
            fields = [(0, 3), (2, 3)] + s.spectral(s.LONG, 1) + [(0, 2), (1, 1)]
            fields += [(0, 1)] + left[0] + ls[0] + s.spectral(left, 0) + s.spectral(ls, 1)
            fields += [(1, 1)] + pair[0] + [(2, 2)] + s.spectral(pair, 0) + s.spectral(pair, 1)
            fields += [(0, 1)] + centre[0] + s.spectral(centre, 0)
            packets.append(frame(4, seq, audio=bits(fields)))
            output = (s.blocks(left), s.blocks(pair, 0, True), s.blocks(centre),
                      s.blocks(ls, 1), s.blocks(pair, 1, True), s.blocks(s.LONG, 1))
            for history, blocks in zip(channels, output):
                history.extend(blocks)
        s.Switching.check(self, packets, channels)

    def test_directory_and_presentation_limits(self):
        for mode, channels in ((2, 3), (3, 5), (4, 6)):
            row, = self.inspect(frame(mode, 1), stream=None)
            track, = row['groups'][0]['audio']
            self.assertEqual((track['channel_mode'], track['channel_count'], track['original_channel_count']),
                             (mode, channels, channels))
        # §4.3.3.7.1 restricts 3.0 to DE or dialogue within M+E + dialogue.
        for config in (0, 1):
            self.run_file(frame(2, 1, config, compat=2), reject=True)
        for mode in (3, 4):
            self.run_file(frame(mode, 1, compat=0), reject=True)
        for before, after in ((3, 4), (4, 3)):
            self.run_file(frame(before, 1) + frame(after, 0), '--preroll', '1', reject=True)

    def test_bounded_channel_elements(self):
        first = frame(4, 1)
        for config in range(4):
            with self.subTest(config=config):
                short = coded_audio(4, config)[:-1]
                self.run_file(first + frame(4, 2, audio=short) + frame(4, 3), reject=True)
        # LFE starts before coding_config. An overlong section cannot
        # consume a second band, and book 12 is reserved.
        valid = coded_audio(4, 0)
        for book, length in ((1, 1), (12, 0)):
            bad = bits([(0, 3), (1, 3), (book, 4), (length, 5), (valid[1] & 1, 1)]) + valid[2:]
            self.run_file(first + frame(4, 2, audio=bad), reject=True)
        for config in (1, 3):
            data = coded_audio(3, config)
            # 3 codec, 2 config and 7 sf_info bits precede chel_matsel.
            reserved = bytes([data[0], data[1] | 15]) + data[2:]
            self.run_file(frame(3, 1, audio=reserved), reject=True)


if __name__ == '__main__':
    Surround.tool = mono.TOOL = sys.argv.pop(1)
    unittest.main()
