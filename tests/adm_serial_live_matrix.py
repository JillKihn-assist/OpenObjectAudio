# SPDX-License-Identifier: Apache-2.0
"""Buffered S-ADM Matrix FIR against an independent model on the programme sample clock.

Each segment of the live reader keeps its own history: samples before the
segment's first frame and after its last delivered frame count as silence.
The model below evaluates the two-stage chain of tests/adm_matrix_fir.py
directly in the time domain, segment by segment, from PCM that is a function
of the absolute programme sample only. Write and pull sizes are unrelated to
the frame length and to each other. Each mismatch is reported as the first
differing programme sample.
"""
import argparse
from array import array
import itertools
import math
import sys
import unittest
from xml.etree import ElementTree as ET

from adm_matrix_controls import coefficient
from fixtures import adm_matrix as mx, adm_matrix_chain as chain
from fixtures.adm_matrix_dynamic import block


N = len(mx.SAMPLES)  # 31 samples per frame.
RATE = 48000
WING = 3599  # Last nonzero odd tap at 48 kHz, W in docs/formats/adm-bw64.md.
TURNS = 360 * 10**80
VARIABLES = {"angle": f"{10 * TURNS + 225}e-1"}
SINGLE = {"TP_0001": mx.TRACKS}
A, LO = chain.BUSES[0], mx.MATRIX[0]
C = mx.INPUTS[2]

# Three coefficient sets. A's C term and Lo's A term change phase, delay and
# gain at block starts. Block gains and coefficient gains ramp from the
# previous block's values. Delays are samples at 48 kHz (BS.2127-1 §6.6.4).
ENCODE = dict(phase=(str(TURNS + 135), "-60", "90"), gain=("0.5", "-0.25", "0.5"), delay=("0.03125", "0.125", "0"))
DECODE = dict(phase=(None, "-135", "0"), gain=("1", "0.5", "-0.25"), delay=("0.03125", "0.0625", "0.125"))
ENCODE_MODEL = dict(angle=(135, -60, 90), weight=(.5, -.25, .5), delay=(1, 6, 0), gain=(.5, 1.5, .5))
DECODE_MODEL = dict(angle=(-22.5, -135, 0), weight=(1, .5, -.25), delay=(1, 3, 6), gain=(.75, .25, 1.25))
SCALES = (1, -.75, .5, 1.25, -1, .875, -.5)


def pcm(n):
    """L, R, C, LFE, Ls, Rs at programme sample n, independent of any frame or segment."""
    scale = SCALES[(n // N) % len(SCALES)]
    return tuple(scale * v for v in mx.SAMPLES[n % N])


def sample_time(n):
    return f"00:00:00.{n:05}S{RATE}"


def scene(k, position, counter):
    """The chain fixture with coefficient set k in one block at the given programme position."""
    root = chain.document()
    root.set("version", "ITU-R_BS.2076-3")
    attrib = {name: values[k] for name, values in ENCODE.items()}
    coefficient(root, A, C).attrib = attrib
    attrib = {name: values[k] for name, values in DECODE.items() if values[k] is not None}
    if k == 0:
        attrib["phaseVar"] = "-angle"
    coefficient(root, LO, A).attrib = attrib
    for channel, model in ((A, ENCODE_MODEL), (LO, DECODE_MODEL)):
        row = block(root, channel)
        row.find("gain").text = str(model["gain"][k])
        row.attrib.update(audioBlockFormatID=f"AB_{channel[3:]}_{counter:08X}",
                          rtime=sample_time(position), duration=f"00:00:00.{N:05}S{RATE}")
    return root


def frame(counter, position, k, *, kind="full", local=False, flow=None):
    """One S-ADM frame. Intermediate frames carry only the two changing channels."""
    root = scene(k, position, counter)
    xml = ET.Element("frame", version="ITU-R_BS.2125-1")
    header = ET.SubElement(xml, "frameHeader")
    attributes = dict(frameFormatID=f"FF_{counter:08X}", type=kind, start=sample_time(position),
                      duration=f"{N}S{RATE}")
    if flow:
        attributes["flowID"] = flow
    if local:
        attributes["timeReference"] = "local"
    ET.SubElement(header, "frameFormat", attributes)
    if kind != "intermediate":
        for key, indices in SINGLE.items():
            mapping = ET.SubElement(header, "transportTrackFormat", transportID=key,
                                    numTracks=str(len(indices)), numIDs=str(len(indices)))
            for local_track, index in enumerate(indices, 1):
                track = ET.SubElement(mapping, "audioTrack", trackID=str(local_track))
                ET.SubElement(track, "audioTrackUIDRef").text = mx.UIDS[index]
    else:
        for element in list(root):
            if element.get("audioChannelFormatID") not in (A, LO):
                root.remove(element)
    if local:
        for row in root.iter("audioBlockFormat"):
            if row.get("rtime") is not None:
                del row.attrib["rtime"], row.attrib["duration"]
                row.set("lstart", f"00000S{RATE}")
                row.set("lduration", f"{N:05}S{RATE}")
    xml.append(root)
    return ET.tostring(xml)


# Odd taps of the windowed ideal quadrature filter, as in docs/formats/adm-bw64.md.
TAPS = tuple((k, 2 * (.42 + .5 * math.cos(math.pi * k / (WING + 1)) + .08 * math.cos(2 * math.pi * k / (WING + 1)))
              / (math.pi * k)) for k in range(1, WING + 1, 2))


def quadrature(x):
    """q[m] = Σ 2 w[k] (x[m−k] − x[m+k]) / (πk) over a finite segment, zero outside it."""
    size = len(x)
    padded = [0.] * (WING + 1) + list(x) + [0.] * (WING + 1)
    q = []
    for m in range(size):
        c = m + WING + 1
        q.append(math.fsum(t * (padded[c - k] - padded[c + k]) for k, t in TAPS))
    return q


def segment_reference(origin, sets, source=pcm):
    """Lo and Ro of one live segment that starts at programme sample origin.

    sets[j] is the coefficient set of the segment's j-th frame. The first frame
    has no predecessor, so its gains are constant. History is zero outside the
    segment on both stages.
    """
    size = N * len(sets)
    x = [source(origin + m) for m in range(size)]
    centre = [row[2] for row in x]

    def ramp(model, name, m):
        j, offset = divmod(m, N)
        now = model[name][sets[j]]
        if j == 0:
            return now
        before = model[name][sets[j - 1]]
        return before + (now - before) * offset / N

    def shifted(values, m):
        return values[m] if m >= 0 else 0.

    def rotated(values, q, m, angle):
        if m < 0:
            return 0.
        radians = math.radians(angle)
        return values[m] * math.cos(radians) - q[m] * math.sin(radians)

    q_centre = quadrature(centre)
    a = []
    for m, (left, _, _, _, ls, _) in enumerate(x):
        k = sets[m // N]
        c = rotated(centre, q_centre, m - ENCODE_MODEL["delay"][k], ENCODE_MODEL["angle"][k])
        a.append(ramp(ENCODE_MODEL, "gain", m) * (left - ls / 2 + ramp(ENCODE_MODEL, "weight", m) * c))
    b = []
    for m, (_, right, _, lfe, _, _) in enumerate(x):
        b.append(1.5 * (right / 2 + lfe / 8 + (x[m - 3][5] / 4 if m >= 3 else 0) - shifted(centre, m - 6) / 4))
    q_a = quadrature(a)
    rows = []
    for m in range(size):
        k = sets[m // N]
        decoded = rotated(a, q_a, m - DECODE_MODEL["delay"][k], DECODE_MODEL["angle"][k])
        lo = ramp(DECODE_MODEL, "gain", m) * (ramp(DECODE_MODEL, "weight", m) * decoded + shifted(b, m - 3) / 2)
        ro = .5 * (b[m] - shifted(a, m - 6) / 2)
        rows.append((lo, ro))
    return rows


def first_difference(rows, reference, origin):
    """The first programme sample whose float32 output is not the rounded reference."""
    if len(rows) != len(reference):
        return origin + min(len(rows), len(reference)), "length", len(rows), len(reference)
    for m, (got, want) in enumerate(zip(rows, reference)):
        for side in (0, 1):
            expected = array("f", [want[side]])[0]
            # The reader rounds once at the output. Allow one float32 step near ties.
            if abs(got[side] - expected) > 1.2e-7 * abs(want[side]) + 1e-12:
                return origin + m, ("Lo", "Ro")[side], got[side], want[side]
    return None


class Run:
    """Drive one buffered reader with independent write and pull clocks."""

    def __init__(self, test, *, writes=(7, 113, 1, 997, 31), pulls=(13, 401, 1, 149, 4096), epoch=5):
        self.test = test
        self.writes, self.pulls = itertools.cycle(writes), itertools.cycle(pulls)
        self.reader = library.adm_serial_reader(sample_rate=RATE, channels=6, epoch=epoch, matrix_fir=True,
                                                matrix_variables=VARIABLES, matrix_max_delay_samples=6)
        self.packets, self.output, self.snapshots = [], [], {}
        self.live = 0  # Output samples pulled before finish().

    def pull_ready(self, finished=False):
        while (result := self.reader.pull(next(self.pulls))) is not None:
            frame, metadata = result
            self.output.append((frame.epoch, frame.start_sample, frame.sample_count, frame, metadata))
            if not finished:
                self.live += frame.sample_count

    def push(self, xml, pcm_at=None):
        packet = self.reader.push(xml)
        header = packet.header
        self.packets.append((packet.status, packet.epoch, header.start_sample, header.sample_count))
        self.snapshots[(packet.epoch, header.start_sample)] = self.reader.metadata
        position = header.start_sample
        source = pcm_at or pcm
        while self.reader.remaining:
            count = min(next(self.writes), self.reader.remaining)
            data = array("f", (source(position + i)[t] for i in range(count) for t in mx.TRACKS))
            accepted = self.reader.write(data)
            position += accepted
            before = len(self.output)
            self.pull_ready()
            # A full buffer accepts nothing until output is taken.
            self.test.assertTrue(accepted or len(self.output) > before)
        return packet

    def finish(self):
        self.reader.finish()
        self.pull_ready(finished=True)
        self.reader.close()

    def segments(self):
        """Contiguous output per epoch run: (epoch, start, rows), checking metadata ownership."""
        runs = []
        for epoch, start, count, frame, metadata in self.output:
            # A pull never crosses an input snapshot. Its metadata is the
            # snapshot pushed for the frame that owns the output time.
            owner = (start // N) * N
            if (epoch, owner) in self.snapshots:
                self.test.assertEqual(metadata, self.snapshots[(epoch, owner)], f"metadata at {start}")
            self.test.assertLessEqual(start + count, owner + N)
            if metadata is None:
                self.test.assertEqual(frame.planes, ())
                rows = None
            else:
                rows = list(zip(*(frame.plane(b.signal_id) for b in metadata.bindings)))
            if runs and runs[-1][0] == epoch and runs[-1][1] + len(runs[-1][2]) == start and \
                    (rows is None) == (runs[-1][3] is None):
                if rows is not None:
                    runs[-1][2].extend(rows)
                else:
                    runs[-1][2].extend([None] * count)
            else:
                runs.append([epoch, start, rows if rows is not None else [None] * count, rows])
        return [(epoch, start, rows) for epoch, start, rows, _ in runs]


class LiveMatrixSegmentTests(unittest.TestCase):
    def check(self, segments, expected):
        """expected: (epoch, origin, sets) per delivered segment, or (epoch, origin, frames, None) for waiting."""
        self.assertEqual([(e, s, len(r)) for e, s, r in segments],
                         [(e, s, N * (len(sets) if isinstance(sets, tuple) else sets)) for e, s, sets in expected])
        for (epoch, origin, rows), (_, _, sets) in zip(segments, expected):
            if not isinstance(sets, tuple):
                self.assertTrue(all(row is None for row in rows))
                continue
            difference = first_difference(rows, segment_reference(origin, sets), origin)
            self.assertIsNone(difference, f"epoch {epoch} segment at {origin}: first difference {difference}")

    def test_async_clocks_on_a_long_full_frame_flow(self):
        sets = tuple((3 * j + j // 7) % 3 for j in range(330))
        run = Run(self)
        for j, k in enumerate(sets):
            self.assertEqual(run.push(frame(j + 1, j * N, k)).status, "presented")
        # Output n needs input through n + 2W, so all but the last 7,198
        # samples are pulled while writing.
        self.assertEqual(run.live, len(sets) * N - 2 * WING)
        run.finish()
        self.check(run.segments(), [(5, 0, sets)])

    def test_local_start_point_and_local_time_reference(self):
        sets = (2, 0, 1, 1, 0, 2, 1, 0)
        start = 50 * N
        results = []
        for local in (False, True):
            run = Run(self, writes=(31,), pulls=(4096,) if local else (17, 1, 64))
            for j, k in enumerate(sets):
                packet = run.push(frame(51 + j, start + j * N, k, local=local))
                self.assertEqual((packet.status, packet.epoch), ("presented", 5))
            run.finish()
            segments = run.segments()
            # Output stays on the programme clock and history starts at the first frame.
            self.check(segments, [(5, start, sets)])
            results.append(segments)
        self.assertEqual(results[0], results[1])

    def test_incremental_updates_match_full_frames(self):
        sets = (1, 2, 0, 0, 2, 1, 2, 0, 1)
        outputs = []
        for intermediate in (False, True):
            run = Run(self, writes=(5, 29), pulls=(23, 3))
            for j, k in enumerate(sets):
                kind = "intermediate" if intermediate and j % 4 else "full"
                self.assertEqual(run.push(frame(j + 1, j * N, k, kind=kind)).status, "presented")
            run.finish()
            segments = run.segments()
            self.check(segments, [(5, 0, sets)])
            outputs.append(segments)
        self.assertEqual(outputs[0], outputs[1])

    def test_missing_full_frame_starts_an_independent_segment(self):
        sets = (0, 1, 2, 1, 0, 2, 2, 1)
        run = Run(self)
        for j, k in enumerate(sets):
            if j == 3:
                continue  # Lost in transport: neither its metadata nor its PCM reaches the reader.
            packet = run.push(frame(j + 1, j * N, k))
            self.assertEqual(packet.status, "resynchronised" if j == 4 else "presented")
        run.finish()
        # The first segment is zero-extended after its last frame, the second
        # starts its own history and constant gains at frame 5.
        self.check(run.segments(), [(5, 0, sets[:3]), (6, 4 * N, sets[4:])])

    def test_missing_intermediate_frame_waits_for_the_next_full_frame(self):
        sets = (2, 0, 1, 2, 1, 0, 0, 2, 1, 1)
        run = Run(self, writes=(11,), pulls=(7, 300))
        statuses = []
        for j, k in enumerate(sets):
            if j == 5:
                continue
            statuses.append(run.push(frame(j + 1, j * N, k, kind="full" if j % 4 == 0 else "intermediate")).status)
        run.finish()
        self.assertEqual(statuses, ["presented"] * 5 + ["waiting", "waiting", "resynchronised", "presented"])
        # The waiting interval is delivered as empty scenes. The resynchronised
        # frame is contiguous with it, so the epoch stays.
        self.check(run.segments(), [(5, 0, sets[:5]), (6, 6 * N, 2), (6, 8 * N, sets[8:])])

    def test_repeated_frame_restarts_history_at_the_repeat(self):
        sets = (1, 0, 2, 2, 0, 1, 2)
        run = Run(self, writes=(31,), pulls=(9,))
        order = [0, 1, 2, 3, 3, 4, 5, 6]  # Frame 4 arrives twice.
        for j in order:
            run.push(frame(j + 1, j * N, sets[j]))
        run.finish()
        self.assertEqual([p[0] for p in run.packets], ["presented"] * 4 + ["resynchronised"] + ["presented"] * 3)
        segments = run.segments()
        # The host receives [3N, 4N) twice, once in each epoch.
        self.check(segments, [(5, 0, sets[:4]), (6, 3 * N, sets[3:])])
        # Without the repeat (as AdmSerialReceiver delivers it) the stream is one segment.
        clean = Run(self, writes=(31,), pulls=(9,))
        for j, k in enumerate(sets):
            clean.push(frame(j + 1, j * N, k))
        clean.finish()
        (_, _, whole), = clean.segments()
        self.check(clean.segments(), [(5, 0, sets)])
        # The repeat cuts the first segment's right wing. The first Lo sample
        # that reads bus A (decode delay 3) already differs, 90 samples before
        # the repeated frame.
        epoch, origin, rows = segments[0]
        self.assertEqual(first_difference(rows, whole[:len(rows)], 0)[:2], (DECODE_MODEL["delay"][sets[0]], "Lo"))

    def test_media_clock_step_is_read_on_the_frame_clock(self):
        # A host that pairs frames with PCM by media timestamp (as from
        # AdmSerialReceiver with realigned set) hands the reader PCM from a
        # shifted media position. Frames stay contiguous, so the filter runs
        # across the splice on the frame clock.
        sets = (0, 2, 1, 0, 2)
        step = 480

        def media(n):
            return pcm(n + (step if n >= 3 * N else 0))

        run = Run(self, writes=(31,), pulls=(4096,))
        for j, k in enumerate(sets):
            self.assertEqual(run.push(frame(j + 1, j * N, k), pcm_at=media).status, "presented")
        run.finish()
        (epoch, origin, rows), = run.segments()
        self.assertIsNone(first_difference(rows, segment_reference(0, sets, media), 0))
        # Against PCM without the step, the right wing reaches the splice at
        # once: the first Lo sample that reads bus A (decode delay 1) differs.
        self.assertEqual(first_difference(rows, segment_reference(0, sets), 0)[:2], (DECODE_MODEL["delay"][sets[0]], "Lo"))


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
