# SPDX-License-Identifier: Apache-2.0
"""Time-varying 5.1 → A/B → stereo Matrix chain and a two-pass PCM reference."""
from copy import deepcopy
from xml.etree import ElementTree as ET

if __package__:
    from . import adm_matrix as mx, adm_matrix_chain as chain
else:
    import adm_matrix as mx
    import adm_matrix_chain as chain


def encode(samples):
    """Produce both buses on the encoder clock, including silence between A blocks."""
    buses = []
    for n, (left, right, centre, lfe, ls, _) in enumerate(samples):
        if n < 8.5:
            a = .5 * (left - ls / 2 + (samples[n - 1][2] / 2 if n else 0))
        elif n < 16.5:
            t = (n - 8.5) / 8
            a = (.5 + t) * ((1 - .75 * t) * left + (.5 - t) * samples[n - 6][2] + (.75 * t - .5) * ls)
        elif n < 20.25:
            a = 0
        elif n < 26.25:
            a = .25 * (lfe - .75 * samples[n - 1][2])
        else:
            a = .75 * (.5 * centre + samples[n - 2][5])

        if n < 10.25:
            rs = samples[n - 3][5] if n >= 3 else 0
            c = samples[n - 6][2] if n >= 6 else 0
            b = 1.5 * (right / 2 + lfe / 8 + rs / 4 - c / 4)
        elif n < 19.75:
            t = min(1, (n - 10.25) / 4)
            b = (1.5 - t) * ((.5 - t) * right + lfe / 8 + (.25 - .5 * t) * samples[n - 3][5]
                             + (t - .25) * samples[n - 2][2])
        else:
            b = right + samples[n - 6][4] / 2
        buses.append((a, b))
    return tuple(buses)


def decode(buses):
    """Lo switches delays at the start of its ramp. Ro reads A twice, six samples apart."""
    stereo = []
    for n, (a, b) in enumerate(buses):
        # C → A and A → Lo each delay 1.5 samples, rounded separately to 1.
        if n < 9.5:
            lo = .75 * ((buses[n - 1][0] if n else 0) + (buses[n - 3][1] / 2 if n >= 3 else 0))
        elif n < 17.5:
            t = (n - 9.5) / 8
            lo = (.75 + .5 * t) * ((1 - 1.5 * t) * buses[n - 3][0] + (.5 + t) * buses[n - 1][1])
        elif n < 19:
            lo = 0
        else:
            lo = .5 * (buses[n - 6][0] - .25 * b)
        ro = .5 * (b + a / 4 - (buses[n - 6][0] / 2 if n >= 6 else 0))
        stereo.append((lo, ro))
    return tuple(stereo)


ENCODED = encode(mx.SAMPLES)
STEREO = decode(ENCODED)


def document(form="raw"):
    root = chain.document(form)
    root.set("version", "ITU-R_BS.2076-3")

    def timed(channel, end):
        row = root.find(f"audioChannelFormat[@audioChannelFormatID='{channel}']")
        first = row.find("audioBlockFormat")

        def stamp(samples):
            return f"00:00:00.{int(samples * 4):06}S192000"

        first.attrib.update(rtime=stamp(0), duration=stamp(end))

        def add(start, stop, gain, taps, jump=None):
            block = deepcopy(first)
            block.attrib.update(audioBlockFormatID=f"AB_{channel[3:]}_{len(row) + 1:08X}",
                                rtime=stamp(start), duration=stamp(stop - start))
            block.find("gain").text = str(gain)
            matrix = block.find("matrix")
            matrix.clear()
            for source, weight, delay in taps:
                ET.SubElement(matrix, "coefficient", gain=str(weight), delay=str(delay)).text = source
            if jump is not None:
                flag = ET.SubElement(block, "jumpPosition")
                flag.text = "1"
                if jump:
                    flag.set("interpolationLength", f"{jump}S48000")
            row.append(block)
        return add

    left, right, centre, lfe, ls, rs = mx.INPUTS
    a, b = chain.BUSES
    add_a = timed(a, 8.5)
    add_a(8.5, 16.5, 1.5, ((left, .25, 0), (ls, .25, 0), (centre, -.5, .125)))
    add_a(20.25, 26.25, .25, ((lfe, 1, 0), (centre, -.75, .03125)))
    add_a(26.25, 31, .75, ((centre, .5, 0), (rs, 1, .03126)), jump=0)
    add_b = timed(b, 10.25)
    add_b(10.25, 19.75, .5, ((rs, -.25, .0625), (lfe, .125, 0), (centre, .75, .03126), (right, -.5, 0)), jump=4)
    add_b(19.75, 31, 1, ((right, 1, 0), (ls, .5, .125)), jump=0)
    add_lo = timed(mx.MATRIX[0], 9.5)
    add_lo(9.5, 17.5, 1.25, ((a, -.5, .0625), (b, 1.5, .03125)))
    add_lo(19, 31, .5, ((a, 1, .125), (b, -.25, 0)))
    ro = root.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[1]}']/audioBlockFormat/matrix")
    ET.SubElement(ro, "coefficient", gain="0.25").text = a
    return root


def wave(form="raw"):
    if form == "raw":
        return chain.wave(scene=document())
    # The final ramp products need 27 fractional bits. PCM32 stores them exactly.
    return mx._bw64(document(form), 32, (1, 0), (0, 1), ENCODED if form == "encoded" else STEREO)


def block(scene, channel):
    return scene.find(f"audioChannelFormat[@audioChannelFormatID='{channel}']/audioBlockFormat")


def snapshot(index, *, ramp=True):
    """Each full S-ADM frame contains only its own interval of A. B stays untimed."""
    scene = chain.document()
    scene.set("version", "ITU-R_BS.2076-3")
    n = len(mx.SAMPLES)
    a = block(scene, chain.BUSES[0])
    a.attrib.update(audioBlockFormatID=f"AB_{chain.BUSES[0][3:]}_{index + 1:08X}",
                    rtime=f"00:00:00.{index * n:05}S48000", duration=f"00:00:00.{n:05}S48000")
    if index and ramp:
        a.find("gain").text = "1.5"
        terms = a.find("matrix")
        terms[1].set("gain", "-0.5")
        terms[0], terms[1] = terms[1], terms[0]
    for channel in mx.MATRIX:
        for term in block(scene, channel).find("matrix"):
            term.attrib.pop("delay", None)
    return scene


def delayed_scenes(*, omit=False, increase=False):
    """A ramps, B steps through silence, and the decoder can stop reading A for one frame."""
    scenes = []
    for index in range(4):
        scene = snapshot(index, ramp=index % 2 == 1)
        block(scene, chain.BUSES[1]).find("gain").text = ("1.5", "0.75", "0", "3")[index]
        lo, ro = (block(scene, channel) for channel in mx.MATRIX)
        lo.find("gain").text = ("0.75", "0.25", "1", "0.5")[index]
        lo.find("matrix")[0].set("delay", "0.03125")
        lo.find("matrix")[1].set("delay", "0.125")
        ro.find("matrix")[0].set("delay", "0.125" if increase and index < 2 else "1")
        for matrix in (lo.find("matrix"), ro.find("matrix")):
            if omit and index == 1:
                matrix.remove(matrix.find(f"coefficient[.='{chain.BUSES[0]}']"))
            if index == 2:
                matrix[0], matrix[1] = matrix[1], matrix[0]
        scenes.append(scene)
    return scenes


def delayed_pcm(*, omit=False, increase=False, restart=0):
    """Encode each sample once. Only the decoder coefficients follow the playback clock."""
    n = len(mx.SAMPLES)
    samples = mx.SAMPLES * (4 - restart)
    buses = []
    for i, (_, b) in enumerate(chain.encode(samples)):
        frame, offset = divmod(i, n)
        index = restart + frame
        # The first frame after resync holds its target and has no preceding C input.
        t = offset / n if frame else 1
        if index % 2 == 0:
            t = 1 - t
        centre = samples[i - 1][2] if i else 0
        a = (.5 + t) * (samples[i][0] - samples[i][4] / 2 + (.5 - t) * centre)
        buses.append((a, b * (1, .5, 0, 2)[index]))

    stereo = [None] * (restart * n)
    for i, (_, b) in enumerate(buses):
        index = restart + i // n
        delay = 6 if increase and index < 2 else 48
        near = buses[i - 6][0] if i >= 6 else 0
        far = buses[i - delay][0] if i >= delay else 0
        if omit and index == 1:
            near = far = 0
        lo = (.75, .25, 1, .5)[index] * (near + (buses[i - 1][1] / 2 if i else 0))
        stereo.append((lo, .5 * (b - far / 2)))
    return stereo


if __name__ == "__main__":
    import argparse
    from pathlib import Path

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    directory = parser.parse_args().directory
    directory.mkdir(parents=True, exist_ok=True)
    for form in chain.FORMS:
        (directory / f"dynamic-{form}.wav").write_bytes(wave(form))
