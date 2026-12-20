# SPDX-License-Identifier: Apache-2.0
"""Two synchronous mono transports and a merged two-track AXML reference."""
import struct
from xml.etree import ElementTree as ET

if __package__:
    from . import adm_sxml
else:
    import adm_sxml

sample = adm_sxml.sample


def _pair(xml, second_track=1):
    """Present both objects together, at the left and right front speakers."""
    root = ET.fromstring(xml)
    header = root.find("frameHeader")
    original = root.find("frameHeader/transportTrackFormat")
    if original is not None:
        header.remove(original)
        for n, local in enumerate((1, second_track), 1):
            mapping = ET.SubElement(header, "transportTrackFormat", transportID=f"TP_{n:04X}",
                                    numTracks=str(local), numIDs="1")
            for i in range(1, local):
                ET.SubElement(mapping, "audioTrack", trackID=str(i))
            track = ET.SubElement(mapping, "audioTrack", trackID=str(local))
            ET.SubElement(track, "audioTrackUIDRef").text = f"ATU_{n:08X}"

    adm = root if header is None else root.find("audioFormatExtended")
    programme = adm.find("audioProgramme[@audioProgrammeID='APR_1001']")
    if programme is not None:
        adm.remove(adm.find("audioProgramme[@audioProgrammeID='APR_1002']"))
        programme.set("audioProgrammeName", "Pair")
        ET.SubElement(programme, "audioContentIDRef").text = "ACO_1002"
    for channel, angle in zip(adm.findall("audioChannelFormat"), ("30", "-30")):
        for position in channel.findall(".//position[@coordinate='azimuth']"):
            position.text = angle
    return ET.tostring(root, encoding="utf-8")


def documents(bits=32, *, divided=False, edit_xml=None, second_track=1):
    """Return (sample count, S-ADM bytes) in delivery order, including static parts."""
    parts = [(48, adm_sxml._document(bits, i, 2 if divided else None)) for i in range(3)]
    if divided:
        parts.insert(0, (0, adm_sxml._document(bits, 0, 1)))
    result = []
    for count, source in parts:
        xml = _pair(source, second_track)
        result.append((count, edit_xml(xml) if edit_xml else xml))
    return result


def _wave(tracks, bits, metadata=b"", *, chna=True, rate=48000, frames=144, second_uid=2):
    stride = len(tracks) * (bits // 8)
    fmt = struct.pack("<HHIIHH", 3 if bits == 32 else 1, len(tracks), rate, rate * stride, stride, bits)
    chunks = adm_sxml._chunk(b"fmt ", fmt)
    if chna:
        assigned = [(i, second_uid if n == 2 else n) for i, n in enumerate(tracks, 1) if n]
        rows = b"".join(struct.pack("<H12s14s11sx", i, f"ATU_{n:08X}".encode(),
                                    f"AC_0003{0x1000 + n:04X}_00".encode(), f"AP_0003{0x1000 + n:04X}".encode())
                        for i, n in assigned)
        chunks += adm_sxml._chunk(b"chna", struct.pack("<HH", len(assigned), len(assigned)) + rows)
    values = (sample(track, i) if track else 0.125 for i in range(frames) for track in tracks)
    if bits == 32:
        pcm = struct.pack(f"<{frames * len(tracks)}f", *values)
    else:
        pcm = b"".join(int(x * (1 << (bits - 1))).to_bytes(bits // 8, "little", signed=True) for x in values)
    return adm_sxml._chunk(b"RIFF", b"WAVE" + chunks + metadata + adm_sxml._chunk(b"data", pcm))


def waves(bits=24, *, compressed=False, divided=False, chna=True, edit_xml=None,
          second_rate=48000, second_frames=144, second_bits=None, second_uid=2, second_track=1):
    """Return main, companion and reference bytes. second_uid changes only the companion CHNA.

    The companion carries a distinct +0.125 signal on every unused track before second_track.
    """
    docs = documents(bits, divided=divided, edit_xml=edit_xml, second_track=second_track)
    sxml = adm_sxml._sxml(bits, divided, compressed, True, None, docs)
    main = _wave((1,), bits, adm_sxml._chunk(b"sxml", sxml), chna=chna)
    tracks = (None,) * (second_track - 1) + (2,)
    second = _wave(tracks, second_bits or bits, chna=chna, rate=second_rate, frames=second_frames,
                   second_uid=second_uid)
    axml = _pair(adm_sxml._adm(adm_sxml._elements(bits) + adm_sxml._channels()))
    reference = _wave((1, 2), bits, adm_sxml._chunk(b"axml", axml))
    return main, second, reference


if __name__ == "__main__":
    import argparse
    from pathlib import Path
    import adm_matrix as mx
    import adm_matrix_dynamic as dynamic

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    directory = parser.parse_args().directory
    directory.mkdir(parents=True, exist_ok=True)
    for name, wave in zip(("main.wav", "second.wav", "reference.wav"), waves()):
        (directory / name).write_bytes(wave)
    for index, (_, xml) in enumerate(documents()):
        (directory / f"frame{index}.xml").write_bytes(xml)
    for name, data in mx.split_waves().items():
        (directory / f"{name}.wav").write_bytes(data)
    (directory / "matrix-timed.wav").write_bytes(mx.wave(mx.timed()))
    (directory / "matrix-dynamic.wav").write_bytes(dynamic.wave())
    (directory / "matrix-delay.wav").write_bytes(mx.wave(mx.document(delayed=True)))

    # Equivalent explicit and host-controlled rows. The first six samples
    # excite L, R, C, LFE, Ls and Rs individually.
    scene = mx.document(delayed=True)
    lo = scene.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[0]}']//matrix")
    surround, centre, left = lo.findall("coefficient")
    left.set("phase", "0")
    centre.set("phase", "180")
    surround.attrib = dict(gain="0.25", phase="-180")
    (directory / "matrix-phase.wav").write_bytes(mx.wave(scene))
    centre.attrib = dict(gainVar="fold", delayVar="lag", phaseVar="-turn")
    surround.attrib = dict(gainVar="-rear")
    packet = mx.serial({"TP_0001": mx.TRACKS}, scene=scene)
    sxml = adm_sxml._sxml(24, False, False, False, None, [(len(mx.SAMPLES), packet)])
    wave = mx._bw64(scene, 24, mx.TRACKS, mx.ROWS, mx.SAMPLES, adm_sxml._chunk(b"sxml", sxml))
    (directory / "matrix-controls.wav").write_bytes(wave)
    (directory / "matrix-controls.xml").write_bytes(mx.serial(mx.TRANSPORTS, scene=scene))

    # Keep the six impulses isolated throughout the FIR's lookahead. AXML
    # specifies the angle directly. The two-file SXML mix takes it from the host.
    impulses = mx.SAMPLES[:6] + ((0,) * 6,) * (len(mx.SAMPLES) - 6)
    scene = mx.document()
    centre = scene.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[0]}']//coefficient[.='{mx.INPUTS[2]}']")
    centre.set("phase", "135")
    (directory / "matrix-fir.wav").write_bytes(mx._bw64(scene, 24, mx.TRACKS, mx.ROWS, impulses))
    centre.attrib = dict(gain="0.5", phaseVar="-turn")
    packet = mx.serial(mx.TRANSPORTS, scene=scene)
    sxml = adm_sxml._sxml(24, False, False, False, None, [(len(impulses), packet)])
    for name, tracks in mx.TRANSPORTS.items():
        rows = tuple(k for k in mx.ROWS if k in tracks)
        metadata = adm_sxml._chunk(b"sxml", sxml) if name == "TP_0001" else b""
        wave = mx._bw64(scene, 24, tracks, rows, impulses, metadata)
        (directory / f"matrix-fir-{name}.wav").write_bytes(wave)
