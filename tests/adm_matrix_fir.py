# SPDX-License-Identifier: Apache-2.0
"""Compare file and live Matrix FIR output with finite convolution on each stage clock."""
import argparse
from array import array
import io
import math
import sys
import unittest
from xml.etree import ElementTree as ET

from adm_matrix import interleaved
from adm_matrix_controls import coefficient
from fixtures import adm_matrix as mx, adm_matrix_chain as chain
from fixtures.adm_matrix_dynamic import block
from fixtures.adm_sxml import _chunk, _sxml


N = len(mx.SAMPLES)
SINGLE = {"TP_0001": mx.TRACKS}
WING = 3599  # Last nonzero odd tap at 48 kHz.
TURNS = 360 * 10**80
VARIABLES = {"angle": f"{10 * TURNS + 225}e-1"}


def rotate(samples, m, degrees):
    """Sum over actual source samples, using the signed impulse response at m - i."""
    if m < 0:
        return 0.
    radius = WING + 1

    def tap(k):
        theta = math.pi * k / radius
        window = .42 + .5 * math.cos(theta) + .08 * math.cos(2 * theta)
        return 2 * window / (math.pi * k)

    q = math.fsum(x * tap(m - i) for i, x in enumerate(samples) if (m - i) % 2 and abs(m - i) < radius)
    angle = math.radians(degrees)
    return samples[m] * math.cos(angle) - q * math.sin(angle)


def scene_for(form="raw", index=None):
    """C → A and A → Lo switch angles, delays and gains at each 31-sample boundary."""
    scene = chain.document(form)
    scene.set("version", "ITU-R_BS.2076-3")
    i = index or 0
    a, lo = chain.BUSES[0], mx.MATRIX[0]
    # Both large decimal inputs lose the entire residual angle in binary64.
    coefficient(scene, a, mx.INPUTS[2]).attrib = dict(
        phase=(str(TURNS + 135), "-60", "90")[i], gain=("0.5", "-0.25", "0.5")[i],
        delay=("0.03125", "0.125", "0")[i])
    phase = (dict(phaseVar="-angle"), dict(phase="-135"), dict(phase="0"))[i]
    coefficient(scene, lo, a).attrib = dict(phase, gain=("1", "0.5", "-0.25")[i],
                                            delay=("0.03125", "0.0625", "0.125")[i])
    if index is not None:
        for channel, gains in ((a, ("0.5", "1.5", "0.5")), (lo, ("0.75", "0.25", "1.25"))):
            row = block(scene, channel)
            row.find("gain").text = gains[i]
            row.attrib.update(audioBlockFormatID=f"AB_{channel[3:]}_{i + 1:08X}",
                              rtime=f"00:00:00.{i * N:05}S48000", duration=f"00:00:00.{N:05}S48000")
    return scene


def chain_pcm(form="raw", blocks=1):
    if form == "applied":
        return chain.STEREO
    samples = mx.SAMPLES * blocks
    a, b = zip(*chain.encode(samples))
    if form == "raw":
        centre = [row[2] for row in samples]
        a = []
        for n, (left, _, _, _, ls, _) in enumerate(samples):
            i, offset = divmod(n, N)
            t = offset / N
            gain = (.5, .5 + t, 1.5 - t)[i]
            weight = (.5, .5 - .75 * t, -.25 + .75 * t)[i]
            c = rotate(centre, n - (1, 6, 0)[i], (135, -60, 90)[i])
            a.append(gain * (left - ls / 2 + weight * c))

    # Filter the complete finite bus, including encoded samples on either side of a block change.
    rows = []
    for n in range(len(samples)):
        i, offset = divmod(n, N)
        t = offset / N
        gain = (.75, .75 - .5 * t, .25 + t)[i]
        weight = (1, 1 - .5 * t, .5 - .75 * t)[i]
        decoded = rotate(a, n - (1, 3, 6)[i], (-22.5, -135, 0)[i])
        lo = gain * (weight * decoded + (b[n - 3] / 2 if n >= 3 else 0))
        ro = .5 * (b[n] - (a[n - 6] / 2 if n >= 6 else 0))
        rows.append((lo, ro))
    return rows


def quarter_turns(stages):
    scene = mx.document() if stages == 1 else chain.document()
    source = mx.INPUTS[2]
    if stages == 2:
        coefficient(scene, chain.BUSES[0], source).attrib = {"phase": "90"}
        source = chain.BUSES[0]
    coefficient(scene, mx.MATRIX[0], source).attrib = {"phase": "90"}
    return scene


class MatrixFirTests(unittest.TestCase):
    def test_steady_tone_across_window_wrap_and_seek(self):
        # A 1 kHz cosine and a 20 Hz cosine exercise the passband and its
        # lower edge. Compare the interior to the analytic phase advance.
        n = 21600
        w = 2 * math.pi / 48000
        samples = [(0, 0, .25 * (math.cos(1000*w*i) + math.cos(20*w*i)), 0, 0, 0) for i in range(n)]
        scene = mx.document()
        coefficient(scene, mx.MATRIX[0], mx.INPUTS[2]).attrib = {"phase": "60"}
        wav = mx._bw64(scene, 24, mx.TRACKS, mx.ROWS, samples)
        with library.adm_reader(wav, matrix_fir=True) as reader:
            signal = reader.metadata.bindings[0].signal_id
            left = array("f")
            while (frame := reader.read(511)) is not None:
                left.extend(frame.plane(signal))
            self.assertEqual(len(left), n)
            phi = math.pi / 3
            for i in range(3600, n - 3600):
                ideal = .25 * (math.cos(1000*w*i + phi) + math.cos(20*w*i + phi))
                self.assertAlmostEqual(left[i], ideal, delta=9e-5)
            for start in (n - 100, 3500, 17851, 0):
                reader.seek(start)
                frame = reader.read(277)
                self.assertEqual(frame.plane(signal), left[start:start+277])

    def test_lookahead_consumes_only_the_nonzero_wings(self):
        # The callback has exactly enough audio for the requested outputs.
        # At 48 kHz each centred stage needs 3599 future samples.
        class LimitedInput(io.BytesIO):
            available = None

            def read(self, size=-1):
                if self.available is not None and self.tell() + size > self.available:
                    raise OSError("PCM beyond the available filter support")
                return super().read(size)

        for stages in (1, 2):
            scene = quarter_turns(stages)
            data = mx._bw64(scene, 24, mx.TRACKS, mx.ROWS, mx.SAMPLES * 300)
            stream = LimitedInput(data)
            pcm = data.index(b"data\xff\xff\xff\xff") + 8
            with self.subTest(stages=stages), library.adm_reader(stream, matrix_fir=True) as reader:
                stream.available = pcm + 3 * len(mx.TRACKS) * (1 + stages * WING)
                first = reader.read(1)
                self.assertEqual((first.start_sample, first.sample_count), (0, 1))
                with self.assertRaises(ooa.Error) as error:
                    reader.read(257)
                self.assertEqual((error.exception.status_name, reader.position, reader.epoch), ("io_error", 1, 0))
                self.assertIsInstance(error.exception.__cause__, OSError)
                stream.available = None
                retry = reader.read(257)
                self.assertEqual((retry.start_sample, retry.sample_count), (1, 257))
                reader.seek(0)
                full = reader.read(4096)
                for signal in first.signal_ids:
                    self.assertEqual(first.plane(signal)[0], full.plane(signal)[0])
                    self.assertEqual(retry.plane(signal), full.plane(signal)[1:258])

    def check_reads(self, reader, expected, seeks=()):
        self.assertEqual(reader.metadata.readable_frames, len(expected))
        self.assertEqual(tuple(b.channel_id for b in reader.metadata.bindings), mx.INPUTS[:2])

        def drain(start, size):
            rows = []
            while (frame := reader.read(size)) is not None:
                self.assertEqual((frame.start_sample, frame.epoch), (start + len(rows), reader.epoch))
                self.assertTrue(0 < frame.sample_count <= size)
                if reader.metadata.xml_carrier == "sxml":
                    # Filter lookahead may reach EOF while the first snapshot is still playing.
                    self.assertEqual(reader.current_metadata.serial_document, 1 + frame.start_sample // N)
                rows.extend(zip(*(frame.plane(b.signal_id) for b in reader.metadata.bindings)))
            self.assertEqual(start + len(rows), len(expected))
            return rows

        whole = drain(0, len(expected))
        self.check_reference(whole, expected)
        for offset, size in seeks:
            reader.seek(offset)
            self.assertEqual(drain(offset, size), whole[offset:])

    def check_reference(self, whole, expected):
        self.assertEqual(len(whole), len(expected))
        for side, reference in enumerate(zip(*expected)):
            # Round only at the output. Allow tiny differences around exact cancellations.
            for n, value in enumerate(array("f", reference)):
                self.assertAlmostEqual(whole[n][side], value, delta=1e-12, msg=f"side {side}, sample {n}")

    def test_delayed_quarter_turn_impulses(self):
        scene = mx.document()
        scene.find("audioProgramme").set("end", f"00:00:00.{N:05}S48000")
        for channel, angle in zip(mx.MATRIX, ("90", "-90")):
            coefficient(scene, channel, mx.INPUTS[2]).attrib = dict(phase=angle, delay="0.0625")
        centre = [.5 if n == 12 else -.25 if n == N - 1 else 0. for n in range(N)]
        # Two impulses past the programme end would affect opposite parities of the last samples.
        pcm = [(0, 0, c, 0, 0, 0) for c in centre + [.75, -.875]]
        expected = [(v, -v) for v in (rotate(centre, n - 3, 90) for n in range(N))]
        bxml = _chunk(b"bxml", b"\0\0" + ET.tostring(scene))
        for carrier, metadata in (("axml", None), ("bxml", bxml)):
            source = mx._bw64(scene, 24, mx.TRACKS, mx.ROWS, pcm, metadata)
            with self.subTest(carrier=carrier), library.adm_reader(source, matrix_fir=True) as reader:
                self.assertEqual(reader.metadata.source_frames, len(pcm))
                self.check_reads(reader, expected, ((N - 1, 1), (0, 5)))

    def test_direct_phase_only_in_middle_snapshot(self):
        middle = mx.document()
        coefficient(middle, mx.MATRIX[0], mx.INPUTS[2]).set("phase", "-90")
        files = mx.split_scenes(mx.document(), middle, mx.document())
        samples = mx.SAMPLES * 3
        centre = [row[2] for row in samples]
        expected = list(mx.expected(samples=samples))
        for n in range(N, 2 * N):
            left, _, _, _, ls, _ = samples[n]
            expected[n] = left + .5 * rotate(centre, n, -90) - ls / 4, expected[n][1]
        with library.adm_multi_reader(files, matrix_fir=True) as reader:
            self.check_reads(reader, expected, ((2 * N, 3), (N, 2)))

    def test_static_cascade_and_recorded_stages(self):
        for form in chain.FORMS:
            source = chain.wave(form, scene=scene_for(form))
            with self.subTest(form=form), library.adm_reader(source, matrix_fir=True,
                                                              matrix_variables=VARIABLES) as reader:
                lo = reader.metadata.bindings[0]
                if form == "raw":
                    decode, = (t for t in lo.matrix_terms if t.channel_id == chain.BUSES[0])
                    bus = lo.matrix_buses[decode.bus_index]
                    encode, = (t for t in bus.matrix_terms if t.channel_id == mx.INPUTS[2])
                    self.assertEqual((bus.channel_id, encode.track_uid), (chain.BUSES[0], mx.UIDS[2]))
                    self.assertEqual((encode.coefficient_gain, encode.phase_degrees), (-.5, -45))
                    self.assertEqual((decode.coefficient_gain, decode.phase_degrees), (1, -22.5))
                else:
                    self.assertEqual(lo.matrix_buses, ())
                self.check_reads(reader, chain_pcm(form))

    def test_phase_changes_across_blocks_snapshots_and_transports(self):
        scenes = [scene_for(index=i) for i in range(3)]
        pcm = mx.SAMPLES * 3
        serial = [(N, mx.serial(SINGLE, i, scene=s)) for i, s in enumerate(scenes)]
        sxml = _chunk(b"sxml", _sxml(24, False, False, True, None, serial))
        single = mx._bw64(scenes[0], 24, mx.TRACKS, mx.ROWS, pcm, sxml)
        multi = mx.split_scenes(*scenes)
        combined = scene_for(index=0)
        for channel in (chain.BUSES[0], mx.MATRIX[0]):
            row = combined.find(f"audioChannelFormat[@audioChannelFormatID='{channel}']")
            row.extend(block(scene, channel) for scene in scenes[1:])
        axml = mx._bw64(combined, 24, mx.TRACKS, mx.ROWS, pcm)
        expected = chain_pcm(blocks=3)
        for kind, source, opener in (("axml", axml, library.adm_reader), ("sxml", single, library.adm_reader),
                                     ("multi", multi, library.adm_multi_reader)):
            with self.subTest(kind=kind), opener(source, matrix_fir=True, matrix_variables=VARIABLES) as reader:
                self.check_reads(reader, expected, ((2 * N, 1), (N - 1, 5), (N + 2, 11), (0, 7)))

    def drain_snapshots(self, reader, snapshots, epoch, start=0):
        rows = []
        while (result := reader.pull(13)) is not None:
            frame, metadata = result
            i, offset = divmod(len(rows), N)
            self.assertEqual((frame.epoch, frame.start_sample), (epoch, start + len(rows)))
            self.assertTrue(0 < frame.sample_count <= min(13, N - offset))
            self.assertEqual(metadata, snapshots[i])
            rows.extend(zip(*(frame.plane(b.signal_id) for b in metadata.bindings)))
        self.assertEqual(len(rows), N * len(snapshots))
        return rows

    def test_live_cascade_keeps_each_snapshot_and_tracks_by_uid(self):
        expected = chain_pcm(blocks=3)
        epoch = (1 << 44) + 3
        for multi in (False, True):
            options = dict(transports={k: len(t) for k, t in mx.TRANSPORTS.items()}) if multi else dict(channels=6)
            snapshots = []
            with self.subTest(multi=multi), library.adm_serial_reader(
                    sample_rate=48000, epoch=epoch, matrix_fir=True, matrix_variables=VARIABLES,
                    matrix_max_delay_samples=6, **options) as reader:
                # C moves across interfaces for the middle interval, then back.
                for i, tracks in enumerate((mx.TRACKS, mx.TRACKS[::-1], mx.TRACKS)):
                    mapping = ({"TP_0002": tracks[:2], "TP_0001": tracks[2:]} if multi else {"TP_0001": tracks})
                    packet = reader.push(mx.serial(mapping, i, scene=scene_for(index=i)))
                    self.assertEqual((packet.status, packet.epoch), ("presented", epoch))
                    snapshots.append(reader.metadata)
                    for start, end in ((0, 7), (7, N)):
                        if multi:
                            data = {k: interleaved(mx.SAMPLES[start:], t) for k, t in reversed(mapping.items())}
                            at = i * N + start
                            if i == 1 and start == 7:
                                for pos, clock in ((at - 1, epoch), (at, epoch + 1)):
                                    with self.assertRaises(ooa.Error) as error:
                                        reader.write_multi(data, start_sample=pos, epoch=clock)
                                    self.assertEqual((error.exception.status_name, reader.remaining),
                                                     ("invalid_argument", N - start))
                            count = reader.write_multi(data, start_sample=at, epoch=epoch, max_frames=end - start)
                        else:
                            pcm = interleaved(mx.SAMPLES[start:end], tracks)
                            count = reader.write(pcm)
                            pcm[:] = array("f", [0]) * len(pcm)
                        self.assertEqual((count, reader.remaining), (end - start, N - end))
                        self.assertIsNone(reader.pull())
                reader.finish()
                rows = self.drain_snapshots(reader, snapshots, epoch)
                reader.reset()
                self.check_reference(rows, expected)
                for i, metadata in enumerate(snapshots):
                    lo = metadata.bindings[0]
                    a = next(bus for bus in lo.matrix_buses if bus.channel_id == chain.BUSES[0])
                    centre = next(t for t in a.matrix_terms[a.matrix_blocks[-1].first_term:]
                                  if t.channel_id == mx.INPUTS[2])
                    self.assertEqual((centre.track_uid, centre.physical_track, centre.phase_degrees),
                                     (mx.UIDS[2], (1, 6, 1)[i], (-45, -60, 90)[i]))
                    if multi:
                        self.assertEqual((centre.transport_id, centre.transport_track),
                                         ("TP_0001", 4) if i == 1 else ("TP_0002", 1))

    def test_live_discontinuity_flushes_only_the_old_epoch(self):
        expected = chain_pcm()
        with library.adm_serial_reader(sample_rate=48000, channels=6, epoch=9, matrix_fir=True,
                                       matrix_variables=VARIABLES) as reader:
            reader.push(mx.serial(SINGLE, scene=scene_for()))
            old = reader.metadata
            self.assertEqual(reader.write(interleaved()), N)
            self.assertIsNone(reader.pull())
            # Drop the middle interval. Neither wing may span the missing samples.
            packet = reader.push(mx.serial(SINGLE, 2, scene=scene_for()))
            self.assertEqual((packet.status, packet.epoch), ("resynchronised", 10))
            new = reader.metadata
            inverted = array("f", (-x for x in interleaved()))
            self.assertEqual(reader.write(inverted), 0)
            self.check_reference(self.drain_snapshots(reader, [old], 9), expected)
            self.assertEqual((reader.remaining, reader.metadata), (N, new))
            self.assertEqual(reader.write(inverted), N)
            self.assertIsNone(reader.pull())
            reader.finish()
            native, metadata = reader.pull_native()
            with native:
                self.assertIsNone(reader.pull())
                reader.reset()
                self.assertEqual(metadata, new)
                frame = native.copy()
            self.assertEqual((frame.epoch, frame.start_sample, frame.sample_count), (10, 2 * N, N))
            rows = list(zip(*(frame.plane(b.signal_id) for b in metadata.bindings)))
            self.check_reference(rows, [(-left, -right) for left, right in expected])

    def test_live_reset_waiting_and_retry_after_early_finish(self):
        with library.adm_serial_reader(sample_rate=48000, channels=6, epoch=4, matrix_fir=True,
                                       matrix_variables=VARIABLES) as reader:
            for i, count in enumerate((N, N - 1)):
                reader.push(mx.serial(SINGLE, i, scene=scene_for()))
                self.assertEqual(reader.write(interleaved(mx.SAMPLES[:count])), count)
            reader.reset()
            self.assertEqual((reader.remaining, reader.metadata, reader.pull()), (0, None, None))

            update = ET.fromstring(mx.serial({}, 1))
            update.remove(update.find("audioFormatExtended"))
            update.find("frameHeader/frameFormat").set("type", "intermediate")
            waiting = reader.push(ET.tostring(update))
            self.assertEqual((waiting.status, waiting.epoch, reader.metadata), ("waiting", 5, None))
            self.assertEqual(reader.write(interleaved()), N)
            gap, metadata = reader.pull()
            self.assertEqual((gap.epoch, gap.start_sample, gap.sample_count), (5, N, N))
            self.assertEqual((gap.elements, gap.planes, metadata), ((), (), None))

            restored = reader.push(mx.serial(SINGLE, 2, scene=scene_for()))
            self.assertEqual(restored.status, "resynchronised")
            snapshot = reader.metadata
            self.assertEqual(reader.write(interleaved(mx.SAMPLES[:-1])), N - 1)
            with self.assertRaises(ooa.Error) as error:
                reader.finish()
            self.assertEqual((error.exception.status_name, reader.remaining, reader.pull()),
                             ("invalid_argument", 1, None))
            bad = interleaved(mx.SAMPLES[-1:])
            bad[mx.TRACKS.index(2)] = float("nan")
            with self.assertRaises(ooa.Error) as error:
                reader.write(bad)
            self.assertEqual((error.exception.status_name, reader.remaining), ("corrupt", 1))
            self.assertEqual(reader.write(interleaved(mx.SAMPLES[-1:])), 1)
            reader.finish()
            self.check_reference(self.drain_snapshots(reader, [snapshot], restored.epoch, 2 * N), chain_pcm())

    def test_live_delay_limit_on_each_stage(self):
        for row, source in ((chain.BUSES[0], mx.INPUTS[2]), (mx.MATRIX[0], chain.BUSES[0])):
            scene = scene_for()
            coefficient(scene, row, source).set("delay", "0.15")  # Seven samples at 48 kHz.
            with self.subTest(row=row), library.adm_serial_reader(
                    sample_rate=48000, channels=6, matrix_fir=True, matrix_variables=VARIABLES,
                    matrix_max_delay_samples=6) as reader:
                first = reader.push(mx.serial(SINGLE, scene=scene_for()))
                self.assertEqual(reader.write(interleaved()), N)
                with self.assertRaises(ooa.Error) as error:
                    reader.push(mx.serial(SINGLE, 2, scene=scene))
                self.assertEqual(error.exception.status_name, "limit_exceeded")
                retry = reader.push(mx.serial(SINGLE, 2, scene=scene_for()))
                self.assertEqual(retry.epoch, first.epoch + 1)
                previous, _ = reader.pull()
                self.assertEqual((previous.start_sample, previous.sample_count, previous.epoch), (0, N, first.epoch))

    def test_live_lookahead_backpressure_and_drain_match_file(self):
        # Place a solitary C impulse exactly on the last contributing tap.
        edge = rotate([0.] * WING + [1.], 0, 90)
        for stages in (1, 2):
            ahead = WING * stages
            samples = list(mx.SAMPLES * 500)  # Long enough to wrap both stages' rings.
            samples[:ahead] = [(0.,) * 6] * ahead
            samples[ahead] = (0., 0., .25, 0., 0., 0.)
            pcm = memoryview(interleaved(samples))
            scene = quarter_turns(stages)
            xml = ET.fromstring(mx.serial(SINGLE, scene=scene))
            xml.find("frameHeader/frameFormat").set("duration", f"{len(samples)}S48000")
            wave = mx._bw64(scene, 24, mx.TRACKS, mx.ROWS, samples)
            with self.subTest(stages=stages), library.adm_reader(wave, matrix_fir=True) as reference, \
                    library.adm_serial_reader(sample_rate=48000, channels=6, matrix_fir=True,
                                              matrix_max_delay_samples=6) as reader:
                reader.push(ET.tostring(xml))
                sent = 0
                while sent < ahead:
                    accepted = reader.write(pcm[6 * sent:6 * ahead])
                    self.assertGreater(accepted, 0)
                    sent += accepted
                self.assertIsNone(reader.pull())
                self.assertEqual(reader.write(pcm[6 * sent:6 * (sent + 1)]), 1)
                sent += 1

                def compare(result):
                    frame, metadata = result
                    self.assertTrue(0 < frame.sample_count <= 997)
                    control = reference.read(frame.sample_count)
                    self.assertEqual((frame.start_sample, frame.sample_count),
                                     (control.start_sample, control.sample_count))
                    self.assertEqual(tuple(b.channel_id for b in metadata.bindings), mx.INPUTS[:2])
                    for live, recorded in zip(metadata.bindings, reference.metadata.bindings):
                        self.assertEqual(frame.plane(live.signal_id), control.plane(recorded.signal_id))

                first = reader.pull(997)
                self.assertEqual(first[0].sample_count, 1)
                impulse = .25 * edge**stages * (1 if stages == 1 else .5 * .75)
                self.assertAlmostEqual(first[0].plane(first[1].bindings[0].signal_id)[0], impulse, delta=impulse * 1e-7)
                compare(first)
                self.assertIsNone(reader.pull())
                retries = 0
                while sent < len(samples):
                    accepted = reader.write(pcm[6 * sent:])
                    sent += accepted
                    self.assertEqual(reader.remaining, len(samples) - sent)
                    if not accepted:
                        retries += 1
                        compare(reader.pull(997))
                self.assertGreater(retries, 0)
                reader.finish()
                while (result := reader.pull(997)) is not None:
                    compare(result)
                self.assertEqual(reference.position, len(samples))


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
