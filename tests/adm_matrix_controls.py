# SPDX-License-Identifier: Apache-2.0
"""Check effective Matrix coefficients, polarity steps and delayed PCM on both stage clocks."""
import argparse
from array import array
import sys
import unittest

from fixtures import adm_matrix as mx, adm_matrix_chain as chain
from fixtures.adm_matrix_dynamic import block


VARIABLES = {"g": "0.25", "d": "0.03125", "p": 180}
N = len(mx.SAMPLES)


def coefficient(scene, row, source):
    return block(scene, row).find(f"matrix/coefficient[.='{source}']")


def controlled_chain(index=None):
    """Static A → Lo, or one of three contiguous snapshots of the two changing rows."""
    scene = chain.document()
    scene.set("version", "ITU-R_BS.2076-3")
    a, lo = chain.BUSES[0], mx.MATRIX[0]
    i = index or 0
    centre = (dict(gainVar="g", phaseVar="p"), dict(gain="0.75", phase="360"),
              dict(gainVar="-g", phaseVar="p"))[i]
    decode = (dict(gainVar="-g", phase="-180"), dict(gain="0.5", phase="0"),
              dict(gainVar="g", phaseVar="p"))[i]
    coefficient(scene, a, mx.INPUTS[2]).attrib = dict(centre, delayVar="d")
    coefficient(scene, lo, a).attrib = dict(decode, delayVar="d")
    if index is not None:
        for channel in (a, lo):
            row = block(scene, channel)
            row.attrib.update(audioBlockFormatID=f"AB_{channel[3:]}_{i + 1:08X}",
                              rtime=f"00:00:00.{i * N:05}S48000", duration=f"00:00:00.{N:05}S48000")
            if i == 1:
                matrix = row.find("matrix")
                matrix[0], matrix[1] = matrix[1], matrix[0]
    return scene


def chain_pcm(frames):
    # C → A and A → Lo each round 1.5 samples down to one. Evaluate A
    # before shifting it so that delayed samples keep their original phase.
    samples = mx.SAMPLES * frames
    buses = []
    for n, (_, b) in enumerate(chain.encode(samples)):
        i, offset = divmod(n, N)
        t = offset / N
        weight = (-.25, .25 + .5 * t, -(.75 - t))[i]
        centre = samples[n - 1][2] if n else 0
        a = .5 * (samples[n][0] - samples[n][4] / 2 + weight * centre)
        buses.append((a, b))

    stereo = []
    for n, (_, b) in enumerate(buses):
        i, offset = divmod(n, N)
        t = offset / N
        weight = (.25, -.25 + .75 * t, -(.5 - .25 * t))[i]
        lo = (weight * buses[n - 1][0] if n else 0) + (buses[n - 3][1] / 2 if n >= 3 else 0)
        ro = b - (buses[n - 6][0] / 2 if n >= 6 else 0)
        stereo.append((.75 * lo, .5 * ro))
    return stereo


class MatrixControlTests(unittest.TestCase):
    def check_pcm(self, frame, bindings, expected, start):
        self.assertEqual((frame.start_sample, frame.sample_rate), (start, 48000))
        self.assertGreater(frame.sample_count, 0)
        self.assertEqual(tuple(b.channel_id for b in bindings), mx.INPUTS[:2])
        self.assertCountEqual(frame.signal_ids, [b.signal_id for b in bindings])
        rows = expected[start:start + frame.sample_count]
        for side, binding in enumerate(bindings):
            self.assertEqual(frame.plane(binding.signal_id), array("f", (row[side] for row in rows)),
                             f"side {side}, samples [{start}, {start + len(rows)})")

    def check_reads(self, reader, expected, seeks=()):
        self.assertEqual(reader.metadata.readable_frames, len(expected))
        for epoch, (offset, size) in enumerate(((0, 128), *seeks)):
            if epoch:
                reader.seek(offset)
            while (frame := reader.read(size)) is not None:
                self.assertEqual(frame.epoch, epoch)
                self.assertLessEqual(frame.sample_count, size)
                self.check_pcm(frame, reader.current_metadata.bindings, expected, offset)
                offset += frame.sample_count
            self.assertEqual(offset, len(expected))

    def test_constant_phase_opt_in(self):
        scene = mx.document()
        # The odd half-turn count would round to an even number in binary64.
        coefficient(scene, mx.MATRIX[0], mx.INPUTS[2]).set("phase", str(-180 * (2**53 + 1)))
        coefficient(scene, mx.MATRIX[1], mx.INPUTS[2]).set("phase", "3.60e+2")
        expected = [(left - centre / 2 - ls / 4, right - centre / 4 + .75 * rs)
                    for left, right, centre, _, ls, rs in mx.SAMPLES]
        with library.adm_reader(mx.wave(scene), matrix_variables={}) as reader:
            self.check_reads(reader, expected)

    def test_direct_fractional_steps_and_decimal_delays(self):
        scene = mx.timed()
        lo = scene.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[0]}']")
        _, ramp, short, step = lo.findall(f"audioBlockFormat/matrix/coefficient[.='{mx.INPUTS[2]}']")
        ramp.attrib = dict(gainVar="g", phaseVar="-p", delayVar="-early")
        short.attrib = dict(gainVar="-g", delayVar="d")
        step.attrib = dict(gainVar="g", phaseVar="p", delayVar="d")
        # -early and d map to the same double. Only d is an exact half-sample tie.
        values = dict(VARIABLES, early="-0.0312500000000000001")
        expected = []
        for n, (left, right, centre, _, ls, rs) in enumerate(mx.SAMPLES):
            if n < 8.5:
                gain, weight, delay = 1, .5, 1
            elif n < 15.25:
                t = (n - 8.5) / 6.75
                gain, weight, delay = 1 + t, -(.5 - .25 * t), 2
            elif n < 23:
                t = min(1, (n - 15.25) / 2.5)
                gain, weight, delay = 2 - 1.5 * t, .25 - .5 * t, 1
            else:
                gain, weight, delay = 1, -.25, 1
            source = mx.SAMPLES[n - delay][2] if n >= delay else 0
            expected.append((gain * (left + weight * source - ls / 4), right - centre / 4 + .75 * rs))
        with library.adm_reader(mx.wave(scene), matrix_variables=values) as reader:
            terms = reader.metadata.bindings[0].matrix_terms
            self.assertEqual([(t.delay_samples, t.start_coefficient_gain, t.coefficient_gain, t.gain)
                              for t in terms if t.channel_id == mx.INPUTS[2]],
                             [(1, .5, .5, .5), (2, -.5, -.25, -.5), (1, .25, -.25, -.125), (1, -.25, -.25, -.25)])
            self.check_reads(reader, expected, ((16, 1), (9, 3)))

    def test_static_cascade(self):
        with library.adm_reader(chain.wave(scene=controlled_chain()), matrix_variables=VARIABLES) as reader:
            term, = (t for t in reader.metadata.bindings[0].matrix_terms
                     if t.channel_id == mx.INPUTS[2] and t.encoding.channel_id == chain.BUSES[0])
            path = term.encoding
            self.assertEqual((path.coefficient_gain, path.block_gain, path.delay_samples), (-.25, .5, 1))
            self.assertEqual((path.decode_coefficient_gain, path.decode_delay_samples), (.25, 1))
            self.assertEqual((term.gain, term.delay_samples), (-.25 * .5 * .25 * .75, 2))
            self.check_reads(reader, chain_pcm(1))

    def test_sxml_seek_through_phase_steps(self):
        files = mx.split_scenes(*(controlled_chain(i) for i in range(3)))
        with library.adm_multi_reader(files, matrix_variables=VARIABLES) as reader:
            self.check_reads(reader, chain_pcm(3), ((2 * N, 1), (N + 1, 5), (N - 1, 7)))

    def test_live_history_after_track_move(self):
        expected = chain_pcm(3)
        with library.adm_serial_reader(sample_rate=48000, channels=6, matrix_variables=VARIABLES) as reader:
            for i, tracks in enumerate((mx.TRACKS, mx.TRACKS[::-1], mx.TRACKS)):
                reader.push(mx.serial({"TP_0001": tracks}, i, scene=controlled_chain(i)))
                bindings = reader.metadata.bindings
                lo = bindings[0]
                a = next(bus for bus in lo.matrix_buses if bus.channel_id == chain.BUSES[0])
                # Both endpoints use this block's polarity, even on its first sample.
                for row, source, gains in ((a, mx.INPUTS[2], ((-.25, -.25), (.25, .75), (-.75, .25))),
                                           (lo, chain.BUSES[0], ((.25, .25), (-.25, .5), (-.5, -.25)))):
                    current = row.matrix_blocks[-1]
                    term, = (t for t in row.matrix_terms[current.first_term:] if t.channel_id == source)
                    self.assertEqual((current.begin_sample, term.delay_samples), (i * N, 1))
                    self.assertEqual((term.start_coefficient_gain, term.coefficient_gain), gains[i])
                    if row is a:
                        self.assertEqual((term.track_uid, term.physical_track), (mx.UIDS[2], tracks.index(2) + 1))
                for start, stop in ((0, 1), (1, 4), (4, N)):
                    pcm = array("f", (s[k] for s in mx.SAMPLES[start:stop] for k in tracks))
                    self.check_pcm(reader.read(pcm), bindings, expected, i * N + start)
                self.assertEqual(reader.remaining, 0)

    def test_control_admission(self):
        for attrs, values, status in (
                (dict(phase="0"), None, "unsupported"),
                (dict(gainVar="g"), None, "unsupported"),
                (dict(gainVar="G"), VARIABLES, "unsupported"),
                # These values straddle a half-turn and both round to 180 in binary64.
                (dict(phase="180.000000000000000001"), {}, "unsupported"),
                (dict(phaseVar="p"), {"p": "179999999999999999999e-18"}, "unsupported"),
                (dict(delayVar="-d"), VARIABLES, "corrupt"),
                (dict(gain="1", gainVar="g"), VARIABLES, "corrupt"),
                (dict(gainVar="g", gainUnit="linear"), VARIABLES, "corrupt"),
                (dict(delayVar="d", delay="0"), VARIABLES, "corrupt"),
                (dict(phase="0", phaseVar="p"), VARIABLES, "corrupt")):
            scene = mx.document()
            coefficient(scene, mx.MATRIX[0], mx.INPUTS[2]).attrib = attrs
            with self.subTest(attrs=attrs, variables=values):
                with self.assertRaises(ooa.Error) as error:
                    library.adm_reader(mx.wave(scene), matrix_variables=values)
                failure = error.exception
                self.assertEqual((failure.status_name, failure.diagnostic["stage"]), (status, "binding"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--library", required=True)
    parser.add_argument("--python-dir", required=True)
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa

    library = ooa.Library(args.library)
    unittest.main(argv=[sys.argv[0]])
