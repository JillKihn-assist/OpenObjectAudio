# SPDX-License-Identifier: Apache-2.0
"""AC-4 Part 1 metadata framing, state and pre-gain PCM."""
import sys
import unittest

import ac4_mono_cli as mono
import ac4_surround_cli as surround
from ac4_mono_cli import frame
from ac4_mp4 import bits
from ac4_rate_cli import coded_frame


def metadata(drc=((0, 1),), dialogue=((0, 1),), emdf=(), *, prefix=((92, 7), (0, 3))):
    # Table 66. Only the two tools count towards the bit length.
    tools = drc + dialogue
    size = sum(width for _, width in tools)
    header = prefix + ((size % 128, 7), (int(size >= 128), 1))
    if size >= 128:
        header += ((size >> 7, 3), (0, 1))
    return bits(header + tools + ((int(bool(emdf)), 1),) + emdf)


# Tables 71–75, 169, A.62. One home-theatre mode, wideband gains for
# eight subframes. The gainset includes the version and seven differences
# +1 (110), -1 (011), then five zeros (10).
DRC_CONFIG = ((0, 3), (0, 3), (0, 3), (1, 2), (1, 3))
GAINS = ((0, 2), (70, 7), (0b110, 3), (0b011, 3)) + ((0b10, 2),) * 5
GAINSET = ((25, 6), (0, 1)) + GAINS

# Tables 76–78, A.58–A.61. Centre only, eight parameter bands.
# Independent method: absolute 10, +1, -1, then five unchanged.
# Cross-channel method: absolute +1, -1, +1, then five unchanged.
CENTRE = ((1, 1), (0, 2), (1, 2), (1, 3))
INDEPENDENT = CENTRE + ((0b010, 3), (0b001, 3), (0b011, 3), (0b11111, 5))
CROSS = ((1, 1), (1, 2), (2, 2), (1, 3), (0b1101, 4), (0b100, 3), (0b1111, 4), (0, 5))


def surround_fields(mode):
    # Tables 67, 69. LoRo, LtRt and both loudness corrections.
    lfe = 'LFE' in surround.SPEAKERS[mode]
    basic = ((91, 7), (1, 1), (0, 1), (1, 1), (4, 3), (5, 3), (1, 1), (16, 5),
             (1, 1), (3, 3), (2, 3), (1, 1), (12, 5))
    if lfe:
        basic += ((1, 1), (9, 5))
    # Preferred LtRt, previous downmix and upmix, phase, attenuation flags and DC.
    basic += ((2, 2),)
    if mode < 5:
        basic += ((1, 1), (2, 3), (1, 1), (1, 4))
    elif mode <= 6:
        basic += ((1, 1), (2, 2))
    elif mode <= 8:
        basic += ((1, 1),)
    else:
        basic += ((1, 1), (1, 1))
    basic += ((1, 2), (1, 2), (3, 2))
    # C carries dialogue, L inactive, R active. The surrounds and LFE
    # carry just an activity bit. Event probability follows the classifier.
    active = ((1, 1), (3, 2), (0, 1), (2, 2), (3, 2))
    if mode >= 5:
        active += ((2, 2),)
    if lfe:
        active += ((1, 1),)
    return basic + active + ((1, 1), (9, 4))


class Metadata(unittest.TestCase):
    run_file = mono.Mono.run_file

    def check_stream(self, packets, drc=0, dialogue=0, emdf=0, preroll=0):
        # The first input is an I-frame. Later packets inherit its state.
        flags = ('--preroll', str(preroll))
        raw = b''.join(frame(i, 1, independent=i == 1, metadata=m) for i, m in enumerate(packets, 1))
        reference = b''.join(frame(i, 1, independent=i == 1) for i in range(1, len(packets) + 1))
        report, pcm = self.run_file(raw, *flags)
        self.assertEqual(report['input_metadata'], dict(drc_frames=drc, dialogue_frames=dialogue,
                                                        emdf_payloads=emdf))
        self.assertEqual(pcm, self.run_file(reference, *flags)[1])

    def test_gainset_and_inheritance(self):
        first = metadata(((1, 1),) + DRC_CONFIG + GAINSET, INDEPENDENT)
        # No new configuration. Eight temporal differences, then reuse the data.
        update = ((1, 1), (0, 2), (0b001, 3), (0b011, 3), (0b111111, 6))
        second = metadata(((1, 1),) + GAINSET, update)
        keep = metadata(dialogue=((1, 1), (0, 1), (1, 1)))
        self.check_stream([first, second, keep], drc=2, dialogue=3, preroll=1)

        # A new I-frame without either tool starts a fresh configuration.
        for tail in (metadata(((1, 1),) + GAINSET), keep):
            self.run_file(frame(1, 1, metadata=first) + frame(0, 1)
                          + frame(2, 1, independent=False, metadata=tail), reject=True)

    def test_extended_gainset_and_dialogue(self):
        # Version 2. Both size fields extend. Skip exactly 129 opaque bits
        # after the two version bits, preserving the adjacent dialogue data.
        extended = ((3, 6), (1, 1), (2, 2), (0, 1), (2, 2), ((1 << 129) - 1, 129))
        first = metadata(((1, 1),) + DRC_CONFIG + extended, CROSS)
        # Explicit non-I configuration selects the independent method.
        change = ((1, 1), (1, 1)) + CENTRE[1:] + ((0, 1), (0xff, 8))
        self.check_stream([first, metadata(dialogue=change)], drc=1, dialogue=2)

    def test_repeated_curve(self):
        # Mode 0 takes the default film profile. Mode 1 repeats mode 0.
        # Both modes share a single reset flag and two reserved bits.
        modes = ((1, 3), (0, 3), (0, 1), (1, 1), (1, 3), (1, 1), (0, 3), (1, 3))
        first = metadata(((1, 1),) + modes + ((1, 1), (0, 2)))
        self.check_stream([first, metadata(((1, 1), (0, 3)))], drc=2)

    def test_stereo_tools(self):
        # Stereo has one DRC channel group. Send two bands of gains
        # alongside a custom curve with adaptive smoothing.
        modes = ((1, 3), (0, 3), (0, 3), (2, 2), (1, 3), (1, 3))
        curve = ((0, 8), (1, 4), (0, 5), (1, 1), (0, 9), (1, 5), (0, 6),
                 (1, 1), (0, 10), (0, 1), (0, 32), (1, 1), (0, 10), (0, 3))
        # Hybrid cross-channel dialogue, both L and R. The first word
        # is absolute, followed by 15 differences and a contribution.
        stereo = ((1, 1), (3, 2), (0, 2), (6, 3), (16, 5), (0b1101, 4), (0, 15), (9, 5))
        for index, subframes in enumerate((6, 6, 8, 6, 6, 3, 3, 4, 3, 3, 2, 1, 1)):
            differences = ((0b10, 2),) * (2 * subframes - 1)
            gains = ((9 + 2 * len(differences), 6), (0, 1), (0, 2), (70, 7)) + differences
            drc = ((1, 1),) + modes + curve + gains + ((0, 3),)
            raw = coded_frame(index, 1, True, metadata(drc, stereo))
            summary, pcm = self.run_file(raw)
            self.assertEqual(summary['input_metadata'], dict(drc_frames=1, dialogue_frames=1, emdf_payloads=0))
            self.assertEqual(pcm, self.run_file(coded_frame(index, 1, True))[1])
        # A stereo track cannot address a centre dialogue channel.
        self.run_file(coded_frame(3, 1, True, metadata(dialogue=INDEPENDENT)), reject=True)

    def test_surround_mix_and_classification(self):
        # A single wideband gain covers all channels.
        wideband = ((1, 1), (0, 11), (1, 3), (9, 6), (0, 1), (0, 2), (68, 7))
        for mode in surround.SPEAKERS:
            prefix = surround_fields(mode)
            data = metadata(wideband, INDEPENDENT, prefix=prefix)
            report, pcm = self.run_file(surround.frame(mode, 1, metadata=data))
            self.assertEqual(report['input_dialnorm_dbfs'], dict(min=-22.75, max=-22.75))
            self.assertEqual(report['input_metadata'], dict(drc_frames=1, dialogue_frames=1, emdf_payloads=0))
            self.assertEqual(pcm, self.run_file(surround.frame(mode, 1))[1])
            short = surround.frame(mode, 1, metadata=bits(prefix[:-3]))
            self.run_file(short + surround.frame(mode, 2), reject=True)

    def test_surround_gain_groups_and_dialogue(self):
        # Tables 163, 168, 169. L/R/LFE, C and Ls/Rs each have four
        # bands of eight gains. Version 0, one absolute and 95 differences.
        mode = ((1, 1), (0, 9), (3, 2), (1, 3))
        gains = ((7, 6), (1, 1), (3, 2), (0, 1), (0, 2), (66, 7)) + ((0b10, 2),) * 95
        # Table 78. L/R/C cross-channel hybrid, two panning coefficients,
        # one absolute and 23 differences, then signal contribution.
        three = ((1, 1), (3, 2), (1, 2), (7, 3), (8, 5), (14, 5), (0b1101, 4), (0, 23), (7, 5))
        first = metadata(mode + gains, three)
        # Keep the parameters, update both panning coefficients.
        update = ((1, 1), (0, 2), (9, 5), (12, 5), (1, 1))
        second = metadata(((1, 1),) + gains, update)
        # §5.7.9.3.2. The additional pair and LFE share existing groups.
        # One group falls short of the three in each surround layout.
        single = metadata(((1, 1),) + DRC_CONFIG + GAINSET)
        for channel_mode in surround.SPEAKERS:
            raw = (surround.frame(channel_mode, 1, metadata=first)
                   + surround.frame(channel_mode, 2, sync=False, metadata=second))
            report, pcm = self.run_file(raw, '--preroll', '1')
            self.assertEqual(report['input_metadata'], dict(drc_frames=2, dialogue_frames=2, emdf_payloads=0))
            plain = surround.frame(channel_mode, 1) + surround.frame(channel_mode, 2, sync=False)
            self.assertEqual(pcm, self.run_file(plain, '--preroll', '1')[1])
            self.run_file(surround.frame(channel_mode, 1, metadata=single), reject=True)
        self.run_file(surround.frame(4, 1, metadata=metadata(dialogue=three[:-1])), reject=True)

    def test_embedded_emdf(self):
        # Tables 18 and 79. Frame-aligned payload, then extended ID 33
        # with sample offset, duration and group. Payload sizes are in bytes.
        aligned = ((3, 5), (0, 5), (0b110, 3), (4, 5), (3, 2), (2, 8), (0, 1), (0x00ff, 16))
        timed = ((31, 5), (2, 5), (0, 1), (1, 1), (32, 11), (0, 1), (1, 1), (128, 11),
                 (0, 1), (1, 1), (1, 2), (0, 1), (0, 2), (5, 5), (1, 2), (1, 8), (0, 1), (0x42, 8))
        both = aligned + timed
        self.check_stream([metadata(emdf=both + ((0, 5),)), metadata()], emdf=2, preroll=1)
        # Only three padding bits remain when the five-bit terminator is absent.
        for bad in (both, aligned[:-1] + ((0x42, 8),)):
            self.run_file(frame(1, 1, metadata=metadata(emdf=bad)) + frame(2, 1), reject=True)

    def test_tool_boundaries(self):
        # One bit short inside each declared region. The following flag or
        # byte padding would complete the last Huffman word if read across it.
        short_gain = ((24, 6), (0, 1)) + GAINS[:-1] + ((1, 1),)
        short_de = INDEPENDENT[:-1] + ((0b1111, 4), (0, 2))  # Last +1 lacks the final 1 of 001.
        for bad in (bytes.fromhex('b80108'), bytes.fromhex('b80120'), bytes.fromhex('b80110'),
                    metadata(((1, 1),) + DRC_CONFIG + short_gain),
                    metadata(dialogue=short_de, emdf=((0, 5),))):
            self.run_file(frame(1, 1, metadata=bad) + frame(2, 1), reject=True)


if __name__ == '__main__':
    mono.TOOL = sys.argv.pop(1)
    unittest.main()
