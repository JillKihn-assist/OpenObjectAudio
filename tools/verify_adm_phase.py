#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# /// script
# requires-python = ">=3.10,<3.13"
# dependencies = ["numpy==1.26.4"]
# ///
"""Check the installed ADM reader's frequency response and two-stage SXML seeks.

uv run --python 3.12 tools/verify_adm_phase.py --sdk /path/to/sdk
"""
import argparse
import json
import math
from pathlib import Path
import sys
from xml.etree import ElementTree as ET

import numpy as np


ANGLES = (90., -37.25)


def stimulus(rate):
    from fixtures import adm_matrix as matrix

    root = matrix.document()
    for uid in root.findall("audioTrackUID"):
        uid.set("sampleRate", str(rate))
    for row, angle in zip(matrix.MATRIX, ANGLES):
        channel = root.find(f"audioChannelFormat[@audioChannelFormatID='{row}']")
        centre = channel.find(f"audioBlockFormat/matrix/coefficient[.='{matrix.INPUTS[2]}']")
        centre.attrib = {"gain": "1", "phase": str(angle)}
    # Leave 100 ms on either side, independent of the implementation's filter length.
    middle = rate // 10
    samples = [(0,) * 6] * (2 * middle + 1)
    samples[middle] = (0, 0, .5, 0, 0, 0)
    return matrix._bw64(root, 24, matrix.TRACKS, matrix.ROWS, samples, rate=rate), middle


def measure(lib, rate):
    source, middle = stimulus(rate)
    responses = [[], []]
    with lib.adm_reader(source, matrix_fir=True) as reader:
        bindings = reader.metadata.bindings
        while (frame := reader.read(1021)) is not None:
            for response, binding in zip(responses, bindings):
                response.extend(frame.plane(binding.signal_id))
    nfft = 8 * rate  # 1/8 Hz grid
    for response, angle in zip(responses, ANGLES):
        if len(response) != 2 * middle + 1:
            raise ValueError("unexpected impulse response length")
        # Put the impulse at FFT index zero. Negative times wrap to the end.
        x = np.zeros(nfft)
        x[:middle + 1] = response[middle:]
        x[-middle:] = response[:middle]
        h = np.fft.rfft(x) * 2
        target = np.exp(1j * math.radians(angle))
        np.testing.assert_allclose(h[[0, -1]], target.real, atol=1e-6, rtol=0)
        error = h[160:-160] * target.conjugate()  # 20 Hz to Nyquist minus 20 Hz
        db = float(np.max(np.abs(20 * np.log10(np.abs(error)))))
        degrees = float(np.max(np.abs(np.angle(error, deg=True))))
        print(json.dumps(dict(rate=rate, phase=angle, peak_db_error=db, peak_degree_error=degrees)))
        if not (db < .0031 and degrees < .011):
            raise ValueError("out-of-tolerance Matrix phase response")


def serial_reference(x, edges, encode, decode, radius):
    """Convolve full tracks in the frequency domain, then sample at each stage's clock."""
    n = edges[-1]
    k = np.arange(-radius, radius + 1)
    h = np.blackman(len(k))
    h[k % 2 == 0] = 0.
    h[k % 2 == 1] *= 2 / (np.pi * k[k % 2 == 1])
    size = n + len(h) - 1

    def delay(channel, count):
        return np.pad(channel, (count, 0))[:n]

    def stage(channel, terms):
        q = np.fft.irfft(np.fft.rfft(channel, size) * np.fft.rfft(h, size), size)[radius:radius+n]
        signal = channel + 1j * q
        parts = []
        previous = terms[0][2]
        for start, stop, (angle, offset, gain) in zip(edges, edges[1:], terms):
            delayed = delay(signal, offset)[start:stop]
            values = (delayed * np.exp(1j * np.deg2rad(angle))).real
            parts.append(values * np.linspace(previous, gain, stop - start, endpoint=False))
            previous = gain
        return np.concatenate(parts)

    a = .5 * (x[0] - x[4]/2 + stage(x[2], encode))
    b = 1.5 * (x[1]/2 + x[3]/8 + delay(x[5], 3)/4 - delay(x[2], 6)/4)
    return np.stack([.75 * (stage(a, decode) + delay(b, 3)/2), .5 * (b - delay(a, 6)/2)], axis=1)


def serial_files(samples, edges, encode, decode, mapping):
    from fixtures import adm_matrix as mx, adm_matrix_chain as chain
    from fixtures.adm_sxml import _chunk, _sxml

    frames = []
    root = chain.document()  # CHNA uses the same track IDs in every snapshot.
    for i, (start, stop) in enumerate(zip(edges, edges[1:])):
        scene = chain.document()
        scene.set("version", "ITU-R_BS.2076-3")
        begin = f"00:00:00.{start:05}S48000"
        for channel, source, terms in ((chain.BUSES[0], mx.INPUTS[2], encode),
                                       (mx.MATRIX[0], chain.BUSES[0], decode)):
            row = scene.find(f"audioChannelFormat[@audioChannelFormatID='{channel}']/audioBlockFormat")
            row.attrib.update(audioBlockFormatID=f"AB_{channel[3:]}_{i+1:08X}", rtime=begin,
                              duration=f"00:00:00.{stop-start:05}S48000")
            angle, offset, gain = terms[i]
            row.find(f"matrix/coefficient[.='{source}']").attrib = dict(
                phase=str(angle), delay=str(offset / 48), gain=str(gain))
        frame = ET.fromstring(mx.serial(mapping, i, scene=scene))
        frame.find("frameHeader/frameFormat").attrib.update(start=begin, duration=f"{stop-start}S48000")
        frames.append((stop - start, ET.tostring(frame)))
    metadata = _chunk(b"sxml", _sxml(24, False, False, True, None, frames))
    files = {}
    for key, tracks in mapping.items():
        rows = tuple(i for i in mx.ROWS if i in tracks)
        files[key] = mx._bw64(root, 24, tracks, rows, samples, metadata)
        metadata = b""
    return files, frames


def live_windows(lib, mapping, documents, x, baseline):
    """Deliver the same programme in irregular PCM blocks without a file cursor."""
    multi = len(mapping) > 1
    config = (dict(transports={k: len(t) for k, t in mapping.items()}) if multi
              else dict(channels=x.shape[0]))
    inputs = {k: x[list(t)].T.astype("f", order="C").ravel() for k, t in mapping.items()}
    sent = received = 0
    with lib.adm_serial_reader(sample_rate=48000, matrix_fir=True, **config) as reader:
        def collect():
            nonlocal received
            while (item := reader.pull(509)) is not None:
                frame, metadata = item
                if (frame.start_sample != received or frame.epoch != 0 or not frame.sample_count
                        or not received + frame.sample_count <= sent):
                    raise ValueError(f"live S-ADM clock mismatch at {received}")
                pcm = np.stack([frame.plane(row.signal_id) for row in metadata.bindings], axis=1)
                expected = baseline[received:received + frame.sample_count]
                np.testing.assert_array_equal(pcm.view(np.uint32), expected.view(np.uint32))
                received += frame.sample_count

        for length, xml in documents:
            header = reader.push(xml)
            end = sent + length
            while reader.remaining:
                stop = min(end, sent + 1 + (sent % 4093))
                blocks = {k: inputs[k][sent*len(t):stop*len(t)] for k, t in mapping.items()}
                if multi:
                    used = reader.write_multi(blocks, start_sample=sent, epoch=header.epoch)
                else:
                    used = reader.write(blocks["TP_0001"])
                sent += used
                before = received
                collect()
                if not used and received == before:
                    raise ValueError("live S-ADM stalled")
        before_finish = received
        reader.finish()
        collect()
    if received != len(baseline):
        raise ValueError("live S-ADM length mismatch")
    print(json.dumps(dict(transports=len(mapping), live_frames=received, tail_frames=received - before_finish)))


def serial_windows(lib):
    from fixtures import adm_matrix as mx

    edges = (0, 3881, 12119, 20522, 24921, 32701, 48000)
    # Phase in degrees, delay in samples and target gain. Both stages change at each boundary.
    encode = [(90, 0, .5), (0, 4224, .75), (-157.25, 3, -.25), (-90, 24, -.5), (117, 9888, 1.), (0, 1, -1.)]
    decode = [(0, 1296, 1.), (94, 6, -.5), (-90, 4620, .25), (38.25, 0, .75), (90, 96, .5), (-90, 6954, -.25)]
    n = edges[-1]
    x = np.rint(np.random.default_rng(82).uniform(-.25, .25, (6, n)) * 2**23) / 2**23
    radius = 3600  # 75 ms at 48 kHz
    reference = serial_reference(x, edges, encode, decode, radius)
    samples = x.T.tolist()
    baseline = None
    for mapping in ({"TP_0001": mx.TRACKS}, mx.TRANSPORTS):
        files, documents = serial_files(samples, edges, encode, decode, mapping)
        if len(files) == 1:
            reader = lib.adm_reader(files["TP_0001"], matrix_fir=True)
        else:
            reader = lib.adm_multi_reader(files, matrix_fir=True)
        with reader:
            ids = tuple(b.signal_id for b in reader.metadata.bindings)
            regions = [(0, n, n), (0, n, 381), (n - 200, n, 7)]
            for edge in reversed(edges[1:-1]):
                for centre in (edge - radius, edge, edge + radius):
                    regions.append((centre - 3, centre + 14, 5))
            peak = 0.
            for epoch, (start, stop, block) in enumerate(regions):
                if epoch:
                    reader.seek(start)
                pos = start
                parts = []
                while pos < stop:
                    frame = reader.read(min(block, stop - pos))
                    doc = np.searchsorted(edges, pos, side="right")
                    if (frame is None or frame.start_sample != pos or frame.epoch != epoch or frame.sample_rate != 48000
                            or reader.current_metadata.serial_document != doc
                            or not 0 < frame.sample_count <= min(stop, edges[doc]) - pos):
                        raise ValueError(f"unexpected SXML clock or snapshot at {pos}")
                    parts.append(np.stack([frame.plane(sid) for sid in ids], axis=1))
                    pos += frame.sample_count
                if stop == n and reader.read() is not None:
                    raise ValueError("unexpected SXML tail")
                pcm = np.concatenate(parts)
                if baseline is None:
                    baseline = pcm
                np.testing.assert_array_equal(pcm.view(np.uint32), baseline[start:stop].view(np.uint32))
                np.testing.assert_allclose(pcm, reference[start:stop], rtol=0, atol=1e-7)
                peak = max(peak, float(np.max(np.abs(pcm - reference[start:stop]))))
            print(json.dumps(dict(transports=len(files), seeks=len(regions) - 1, peak_pcm_error=peak)))
        if lib.can_read_adm_serial_fir():
            live_windows(lib, mapping, documents, x, baseline)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    args = parser.parse_args()
    sys.path[:0] = [str(args.sdk / "share/OpenObjectAudio/python"), str(Path(__file__).resolve().parents[1] / "tests")]
    import ooa

    library = ooa.Library.from_prefix(args.sdk)
    for hz in (8000, 32000, 44100, 48000, 88200, 96000, 192000):
        measure(library, hz)
    serial_windows(library)
