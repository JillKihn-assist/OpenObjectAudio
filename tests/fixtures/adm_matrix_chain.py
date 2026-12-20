# SPDX-License-Identifier: Apache-2.0
"""BS.2127-1 §5.2.6.1.1. A 5.1 → two encoded channels → stereo chain in three PCM forms."""
from copy import deepcopy
from xml.etree import ElementTree as ET

if __package__:
    from . import adm_matrix as mx
else:
    import adm_matrix as mx


ENCODE = "AP_00021003"
DECODE = mx.PACK
BUSES = ("AC_00021004", "AC_00021007")
FORMS = {"raw": mx.INPUTS, "encoded": BUSES, "applied": mx.MATRIX}
LINKS = ("encode", "decode", "both")


def encode(samples):
    """A and B share C, with different polarity and delay."""
    rows = []
    for n, (left, right, _, lfe, ls, _) in enumerate(samples):
        a = left - ls / 2 + (samples[n - 1][2] / 2 if n else 0)
        b = right / 2 + lfe / 8 + (samples[n - 3][5] / 4 if n >= 3 else 0)
        if n >= 6:
            b -= samples[n - 6][2] / 4
        rows.append((a / 2, 1.5 * b))
    return tuple(rows)


def decode(buses):
    """C → A → Lo passes two 1.5-sample delays, each rounded to 1 at 48 kHz."""
    rows = []
    for n, (_, b) in enumerate(buses):
        lo = (buses[n - 1][0] if n else 0) + (buses[n - 3][1] / 2 if n >= 3 else 0)
        ro = b - (buses[n - 6][0] / 2 if n >= 6 else 0)
        rows.append((.75 * lo, ro / 2))
    return tuple(rows)


ENCODED = encode(mx.SAMPLES)
STEREO = decode(ENCODED)
SURROUND = tuple(lr + ((a + b) / 2, (a - b) / 8, (3 * a - b) / 4, (3 * b - a) / 4)
                 for lr, (a, b) in zip(STEREO, ENCODED))


def document(form="raw", link="encode"):
    root = mx._scene(FORMS[form], DECODE)
    if form == "raw":
        for ref in root.findall("audioTrackUID/audioPackFormatIDRef"):
            ref.text = ENCODE

    def pack(key, name):
        return ET.SubElement(root, "audioPackFormat", audioPackFormatID=key, audioPackFormatName=name,
                             typeLabel="0002", typeDefinition="Matrix")

    dec = pack(DECODE, "Stereo")
    enc = pack(ENCODE, "Two buses")
    ET.SubElement(enc, "inputPackFormatIDRef").text = "AP_00010003"
    ET.SubElement(dec, "outputPackFormatIDRef").text = mx.STEREO
    if link in ("encode", "both"):
        ET.SubElement(dec, "encodePackFormatIDRef").text = ENCODE
    if link in ("decode", "both"):
        ET.SubElement(enc, "decodePackFormatIDRef").text = DECODE

    def row(parent, channel, gain, terms, output=None):
        ET.SubElement(parent, "audioChannelFormatIDRef").text = channel
        ac = ET.SubElement(root, "audioChannelFormat", audioChannelFormatID=channel, audioChannelFormatName=channel,
                           typeLabel="0002", typeDefinition="Matrix")
        block = ET.SubElement(ac, "audioBlockFormat", audioBlockFormatID=f"AB_{channel[3:]}_00000001")
        if output:
            ET.SubElement(block, "outputChannelFormatIDRef").text = output
        ET.SubElement(block, "gain").text = str(gain)
        matrix = ET.SubElement(block, "matrix")
        for source, coefficient, delay_ms in terms:
            term = ET.SubElement(matrix, "coefficient", gain=str(coefficient))
            term.text = source
            if delay_ms:
                term.set("delay", str(delay_ms))

    # Each pack lists its channels in reverse order. AC references determine the routing.
    left, right, centre, lfe, ls, rs = mx.INPUTS
    a, b = BUSES
    row(enc, b, 1.5, ((right, .5, 0), (centre, -.25, .125), (rs, .25, .0625), (lfe, .125, 0)))
    row(enc, a, .5, ((ls, -.5, 0), (centre, .5, .03125), (left, 1, 0)))
    row(dec, mx.MATRIX[1], .5, ((a, -.5, .125), (b, 1, 0)), right)
    row(dec, mx.MATRIX[0], .75, ((b, .5, .0625), (a, 1, .03125)), left)
    return root


def wave(form="raw", link="encode", *, scene=None):
    """All three forms have identical, exactly representable PCM24 output."""
    if scene is None:
        scene = document(form, link)
    if form == "raw":
        return mx._bw64(scene, 24, mx.TRACKS, mx.ROWS, mx.SAMPLES)
    return mx._bw64(scene, 24, (1, 0), (0, 1), ENCODED if form == "encoded" else STEREO)


def surround(form):
    """Keep Lo/Ro and add four distinct decoder rows for C, LFE, Ls and Rs."""
    root = document(form)
    dec = root.find(f"audioPackFormat[@audioPackFormatID='{DECODE}']")
    dec.find("outputPackFormatIDRef").text = "AP_00010003"
    for k, gains in ((5, (-.25, .75)), (3, (.125, -.125)), (2, (.5, .5)), (4, (.75, -.25))):
        matrix = mx._row(root, dec, f"AC_0002102{k}", mx.INPUTS[k])
        for bus, gain in zip(BUSES, gains):
            ET.SubElement(matrix, "coefficient", gain=str(gain)).text = bus
    return wave(form, scene=root)


def timed_pair():
    """Two objects share a changing decoder. Only the first requires the encoder."""
    root = document()
    root.set("version", "ITU-R_BS.2076-3")
    # C and LFE are silent in the first object. Use their tracks for the second object's A and B.
    ET.SubElement(root.find("audioContent"), "audioObjectIDRef").text = "AO_1002"
    obj = ET.SubElement(root, "audioObject", audioObjectID="AO_1002", audioObjectName="Encoded")
    ET.SubElement(obj, "audioPackFormatIDRef").text = DECODE
    for k, bus in enumerate(BUSES, 2):
        root.find(f"audioObject/audioTrackUIDRef[.='{mx.UIDS[k]}']").text = "ATU_00000000"
        uid = root.find(f"audioTrackUID[@UID='{mx.UIDS[k]}']")
        uid.find("audioChannelFormatIDRef").text = bus
        uid.find("audioPackFormatIDRef").text = DECODE
        ET.SubElement(obj, "audioTrackUIDRef").text = mx.UIDS[k]
    lo = root.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[0]}']")
    first = lo.find("audioBlockFormat")
    first.attrib.update(rtime="00:00:00.00000S48000", duration="00:00:00.00015S48000")
    second = deepcopy(first)
    second.attrib.update(audioBlockFormatID=f"AB_{mx.MATRIX[0][3:]}_00000002",
                         rtime="00:00:00.00015S48000", duration="00:00:00.00016S48000")
    second.find("gain").text = "0.25"
    matrix = second.find("matrix")
    matrix[0].set("gain", "-0.5")
    matrix[1].set("gain", "0.25")
    matrix[0], matrix[1] = matrix[1], matrix[0]
    lo.append(second)
    pcm = [src[:2] + ab + src[4:] for src, ab in zip(mx.SAMPLES, ENCODED)]
    return mx._bw64(root, 24, mx.TRACKS, mx.ROWS, pcm)


def check_ear(path, expected=STEREO):
    """Optional track and loudspeaker checks with EBU ADM Renderer 5bb17b4."""
    import numpy as np
    from ear.fileio import openBw64Adm
    from ear.core.bs2051 import get_layout
    from ear.core.direct_speakers.renderer import DirectSpeakersRenderer
    from ear.core.track_processor import MultiTrackProcessor

    width = len(expected[0])
    targets = ("0+2+0", "0+5+0", "0+7+0", "4+5+0") if width == 2 else ("0+5+0",)
    speakers = get_layout(targets[0]).channel_names
    for size in (1, 7, 31):
        with openBw64Adm(str(path)) as reader:
            tracks = {item.adm_path.audioChannelFormat.id: item.track_spec for item in reader.selected_items}
            processor = MultiTrackProcessor([tracks[channel] for channel in mx.INPUTS[:width]])
            # Normalize PCM24 input to 2^23 as in libooa. EAR uses the largest positive code.
            pcm = [block * ((2**23 - 1) / 2**23) for block in reader.iter_sample_blocks(size)]
            result = np.concatenate([processor.process(reader.sampleRate, block) for block in pcm])
            np.testing.assert_array_equal(result, expected)
            for name in targets:
                layout = get_layout(name)
                renderer = DirectSpeakersRenderer(layout)
                renderer.set_rendering_items(reader.selected_items)
                output = [renderer.render(reader.sampleRate, i * size, block) for i, block in enumerate(pcm)]
                reference = np.zeros((len(expected), len(layout.channels)))
                reference[:, [layout.channel_names.index(ch) for ch in speakers]] = expected
                np.testing.assert_array_equal(np.concatenate(output), reference)


if __name__ == "__main__":
    import argparse
    from pathlib import Path

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--check-ear", action="store_true", help="check each file with Python EAR")
    args = parser.parse_args()
    directory = args.directory
    directory.mkdir(parents=True, exist_ok=True)
    for form in FORMS:
        for link in LINKS:
            path = directory / f"{form}-{link}.wav"
            path.write_bytes(wave(form, link))
            if args.check_ear:
                check_ear(path)
    for form in ("raw", "encoded"):
        path = directory / f"surround-{form}.wav"
        path.write_bytes(surround(form))
        if args.check_ear:
            check_ear(path, SURROUND)
