# SPDX-License-Identifier: Apache-2.0
"""A 5.1 → stereo ADM Direct Matrix and an independently authored stereo control."""
from copy import deepcopy
import struct
from xml.etree import ElementTree as ET

if __package__:
    from .adm_sxml import _chunk, _sxml
else:
    from adm_sxml import _chunk, _sxml


# Common AP_00010003 order: L, R, C, LFE, Ls, Rs. The LFE impulse is intentionally
# absent from the mix. The two following full-band rows cancel in Lo and Ro.
SAMPLES = (
    *(tuple(.25 if i == k else 0 for i in range(6)) for k in range(6)),
    (-.125, 0, .25, 0, 0, 0),
    (0, .0625, .25, 0, 0, 0),
    *(tuple(((17 + 13 * k + i * (k + 5)) % 63 - 31) / 128 for k in range(6)) for i in range(23)),
)
TRACKS = (2, 5, 1, 3, 0, 4)  # Physical track → index into SAMPLES.
TRANSPORTS = {"TP_0002": TRACKS[:2], "TP_0001": TRACKS[2:]}
ROWS = (4, 0, 5, 2, 3, 1)  # CHNA row → index into SAMPLES.
UIDS = tuple(f"ATU_{n:08X}" for n in (0x37, 0x12, 0x21, 0x09, 0x16, 0x33))
INPUTS = tuple(f"AC_0001000{n}" for n in range(1, 7))
MATRIX = ("AC_00021009", "AC_00021002")  # Lo, Ro.
PACK = "AP_00021001"
STEREO = "AP_00010002"


def expected(*, db=False, delayed=False, samples=SAMPLES):
    """Closed-form Lo/Ro in sample order, independent of the XML and track permutations."""
    # BS.2127-1 §6.6.4 rounds 0.03125 ms at 48 kHz (1.5 samples) to one sample.
    centre_gain = 10 ** (-6 / 20) if db else .5
    rows = []
    for i, (left, right, centre, _, ls, rs) in enumerate(samples):
        lo_centre = (samples[i - 1][2] if i else 0) if delayed else centre
        rows.append((left + centre_gain * lo_centre - ls / 4, right - centre / 4 + .75 * rs))
    return tuple(rows)


def _scene(channels, pack, legacy=False):
    root = ET.Element("audioFormatExtended", version="ITU-R_BS.2076-1" if legacy else "ITU-R_BS.2076-2")
    programme = ET.SubElement(root, "audioProgramme", audioProgrammeID="APR_1001", audioProgrammeName="Fold")
    ET.SubElement(programme, "audioContentIDRef").text = "ACO_1001"
    content = ET.SubElement(root, "audioContent", audioContentID="ACO_1001", audioContentName="Impulses")
    ET.SubElement(content, "audioObjectIDRef").text = "AO_1001"
    obj = ET.SubElement(root, "audioObject", audioObjectID="AO_1001", audioObjectName="Pair")
    ET.SubElement(obj, "audioPackFormatIDRef").text = pack
    for k in reversed(range(len(channels))):
        ET.SubElement(obj, "audioTrackUIDRef").text = UIDS[k]
    for k, channel in enumerate(channels):
        uid = ET.SubElement(root, "audioTrackUID", UID=UIDS[k], sampleRate="48000")
        if legacy:
            track_id = "AT_" + channel[3:] + "_01"
            ET.SubElement(uid, "audioTrackFormatIDRef").text = track_id
            if channel in MATRIX:  # Authored channels have no common PCM stream or track definitions.
                stream_id = "AS_" + channel[3:]
                stream = ET.SubElement(root, "audioStreamFormat", audioStreamFormatID=stream_id,
                                       audioStreamFormatName=channel, formatLabel="0001")
                ET.SubElement(stream, "audioChannelFormatIDRef").text = channel
                ET.SubElement(stream, "audioTrackFormatIDRef").text = track_id
                track = ET.SubElement(root, "audioTrackFormat", audioTrackFormatID=track_id,
                                      audioTrackFormatName=channel, formatLabel="0001")
                ET.SubElement(track, "audioStreamFormatIDRef").text = stream_id
        else:
            ET.SubElement(uid, "audioChannelFormatIDRef").text = channel
        ET.SubElement(uid, "audioPackFormatIDRef").text = pack
    return root


def _matrix(root, src, dst):
    pack = ET.SubElement(root, "audioPackFormat", audioPackFormatID=PACK, audioPackFormatName="Mix",
                         typeLabel="0002", typeDefinition="Matrix")
    ET.SubElement(pack, "inputPackFormatIDRef").text = src
    ET.SubElement(pack, "outputPackFormatIDRef").text = dst
    return pack


def _row(root, pack, channel_id, output, legacy=False):
    ET.SubElement(pack, "audioChannelFormatIDRef").text = channel_id
    channel = ET.SubElement(root, "audioChannelFormat", audioChannelFormatID=channel_id,
                            audioChannelFormatName=f"To {output}", typeLabel="0002", typeDefinition="Matrix")
    block = ET.SubElement(channel, "audioBlockFormat", audioBlockFormatID=f"AB_{channel_id[3:]}_00000001")
    ET.SubElement(block, "outputChannelIDRef" if legacy else "outputChannelFormatIDRef").text = output
    return ET.SubElement(block, "matrix")


def document(*, applied=False, legacy=False, db=False, delayed=False):
    """BS.2127-1 §5.2.6.1.1. Both input and pre-mixed tracks reference the Matrix pack."""
    root = _scene(MATRIX if applied else INPUTS, PACK, legacy)
    pack = _matrix(root, "AP_00010003", STEREO)
    # Matrix channels appear in the opposite order to the output pack.
    ro = _row(root, pack, MATRIX[1], INPUTS[1], legacy)
    ET.SubElement(ro, "coefficient", gain="1").text = INPUTS[1]
    ET.SubElement(ro, "coefficient", gain="-0.25").text = INPUTS[2]
    ET.SubElement(ro, "coefficient", gain="0.75").text = INPUTS[5]
    lo = _row(root, pack, MATRIX[0], INPUTS[0], legacy)
    ET.SubElement(lo, "coefficient", gain="-0.25").text = INPUTS[4]
    c = ET.SubElement(lo, "coefficient", gain="0.5")
    c.text = INPUTS[2]
    if db:
        c.attrib.update(gainUnit="dB", gain="-6")
    if delayed:
        c.set("delay", "0.03125")
    ET.SubElement(lo, "coefficient").text = INPUTS[0]
    return root


def timed():
    """Lo changes at 8.5, 15.25 and 23 samples. Ro remains static."""
    root = document()
    root.set("version", "ITU-R_BS.2076-3")
    channel = root.find(f"audioChannelFormat[@audioChannelFormatID='{MATRIX[0]}']")
    template = channel.find("audioBlockFormat")
    channel.remove(template)
    # Times in quarter-samples. The last two blocks use a short ramp and a step.
    for n, (start, duration, gain, centre, delay) in enumerate((
            (0, 34, "1", "0.5", "0.03125"),
            (34, 27, "2", "-0.5", "0.125"),
            (61, 31, "0.5", "0.75", "0.03125"),
            (92, 32, "1", "0.25", "0.03125")), 1):
        block = deepcopy(template)
        block.attrib.update(audioBlockFormatID=f"AB_{MATRIX[0][3:]}_{n:08X}",
                            rtime=f"00:00:00.{start:06}S192000", duration=f"00:00:00.{duration:06}S192000")
        ET.SubElement(block, "gain").text = gain
        block.find(f"matrix/coefficient[.='{INPUTS[2]}']").attrib.update(gain=centre, delay=delay)
        if n >= 3:
            jump = ET.SubElement(block, "jumpPosition")
            jump.text = "1"
            if n == 3:
                jump.set("interpolationLength", "5S96000")
        channel.append(block)
    return root


def timed_expected():
    """BS.2076-3 §9.3 interpolates row and coefficient gains separately."""
    rows = []
    for i, (left, right, centre, _, ls, rs) in enumerate(SAMPLES):
        if i < 8.5:
            gain, c, delay = 1, .5, 1
        elif i < 15.25:
            t = (i - 8.5) / 6.75
            gain, c, delay = 1 + t, .5 - t, 6
        elif i < 23:
            t = min(1, (i - 15.25) / 2.5)
            gain, c, delay = 2 - 1.5 * t, -.5 + 1.25 * t, 1
        else:
            gain, c, delay = 1, .25, 1
        delayed = SAMPLES[i - delay][2] if i >= delay else 0
        rows.append((gain * (left + c * delayed - ls / 4), right - centre / 4 + .75 * rs))
    return tuple(rows)


def _bw64(root, bits, tracks, rows, samples, metadata=None, *, rate=48000):
    step = bits // 8
    stride = step * len(tracks)
    fmt = struct.pack("<HHIIHH", 1, len(tracks), rate, rate * stride, stride, bits)
    chna = bytearray(struct.pack("<HH", len(tracks), len(rows)))
    for k in rows:
        uid = root.find(f"audioTrackUID[@UID='{UIDS[k]}']")
        track = uid.findtext("audioTrackFormatIDRef") or uid.findtext("audioChannelFormatIDRef") + "_00"
        pack = uid.findtext("audioPackFormatIDRef")
        chna.extend(struct.pack("<H12s14s11sx", tracks.index(k) + 1, UIDS[k].encode(), track.encode(), pack.encode()))
    pcm = b"".join(round(row[k] * (1 << (bits - 1))).to_bytes(step, "little", signed=True)
                   for row in samples for k in tracks)
    if metadata is None:
        envelope = ET.Element("ebuCoreMain", xmlns="urn:ebu:metadata-schema:ebuCore_2017")
        ET.SubElement(ET.SubElement(envelope, "coreMetadata"), "format").append(root)
        metadata = _chunk(b"axml", ET.tostring(envelope))
    chunks = _chunk(b"fmt ", fmt) + _chunk(b"chna", chna) + metadata
    chunks += _chunk(b"data", pcm, extended=True)
    ds64 = struct.pack("<QQQI", 4 + 36 + len(chunks), len(pcm), len(samples), 0)
    return struct.pack("<4sI4s", b"BW64", 0xffffffff, b"WAVE") + _chunk(b"ds64", ds64) + chunks


def wave(root, bits=24):
    """Pre-mixed files store the original linear mix on physical tracks Ro, Lo."""
    if len(root.findall("audioTrackUID")) == 2:
        return _bw64(root, bits, (1, 0), (0, 1), expected())
    return _bw64(root, bits, TRACKS, ROWS, SAMPLES)


def precomputed(*, delayed, raw_centre=False):
    """Pre-mixed stereo and an optional second object using the same pack on raw PCM."""
    root = document(applied=True, delayed=delayed)
    samples = expected(delayed=delayed)
    if not raw_centre:
        return _bw64(root, 24, (1, 0), (0, 1), samples)
    ET.SubElement(root.find("audioContent"), "audioObjectIDRef").text = "AO_1002"
    obj = ET.SubElement(root, "audioObject", audioObjectID="AO_1002", audioObjectName="Centre")
    ET.SubElement(obj, "audioPackFormatIDRef").text = PACK
    for k in range(6):
        ET.SubElement(obj, "audioTrackUIDRef").text = UIDS[2] if k == 2 else "ATU_00000000"
    uid = ET.SubElement(root, "audioTrackUID", UID=UIDS[2])
    ET.SubElement(uid, "audioChannelFormatIDRef").text = INPUTS[2]
    ET.SubElement(uid, "audioPackFormatIDRef").text = PACK
    pcm = tuple((lo, ro, src[2]) for (lo, ro), src in zip(samples, SAMPLES))
    return _bw64(root, 24, (1, 0, 2), (0, 1, 2), pcm)


def reference(bits=24, **options):
    """A DirectSpeakers scene with only the expected stereo output, stored Lo then Ro."""
    return _bw64(_scene(INPUTS[:2], STEREO), bits, (0, 1), (0, 1), expected(**options))


def expansion(repeat=1):
    """A two-track source with six explicit output equations, including LFE."""
    root = _scene(INPUTS[:2], PACK)
    pack = _matrix(root, STEREO, "AP_00010003")
    rows = ((2, 0), (0, 2), (.5, .5), (.125, -.125), (.75, -.25), (-.25, .75))
    for k in (3, 5, 1, 2, 4, 0):
        row = _row(root, pack, f"AC_0002101{k}", INPUTS[k])
        for source, gain in enumerate(rows[k]):
            ET.SubElement(row, "coefficient", gain=str(gain)).text = INPUTS[source]
    return _bw64(root, 24, (1, 0), (0, 1), SAMPLES * repeat)


def serial(transports, index=0, *, scene=None):
    """A full S-ADM snapshot with an explicit UID mapping for each transport."""
    if scene is None:
        scene = document()
    rate = scene.find("audioTrackUID").get("sampleRate")
    start = str(index * len(SAMPLES)).zfill(len(rate))
    frame = ET.Element("frame", version="ITU-R_BS.2125-1")
    header = ET.SubElement(frame, "frameHeader")
    ET.SubElement(header, "frameFormat", frameFormatID=f"FF_{index + 1:08X}", type="full",
                  start=f"00:00:00.{start}S{rate}", duration=f"{len(SAMPLES)}S{rate}")
    for key, indices in sorted(transports.items()):
        mapping = ET.SubElement(header, "transportTrackFormat", transportID=key,
                                numTracks=str(len(indices)), numIDs=str(len(indices)))
        for local_track, k in enumerate(indices, 1):
            track = ET.SubElement(mapping, "audioTrack", trackID=str(local_track))
            ET.SubElement(track, "audioTrackUIDRef").text = UIDS[k]
    frame.append(scene)
    return ET.tostring(frame)


def split_waves(*, change=False, delayed=False):
    return split_scenes(document(delayed=delayed), document(db=change, delayed=delayed))


def split_scenes(*scenes):
    """Carry C, Rs separately from the remaining inputs. The first file holds the snapshots."""
    docs = [(len(SAMPLES), serial(TRANSPORTS, i, scene=scene)) for i, scene in enumerate(scenes)]
    metadata = _chunk(b"sxml", _sxml(24, False, False, True, None, docs))
    files = {}
    for key, tracks in TRANSPORTS.items():
        rows = tuple(k for k in ROWS if k in tracks)
        files[key] = _bw64(scenes[0], 24, tracks, rows, SAMPLES * len(scenes), metadata)
        metadata = b""
    return files


if __name__ == "__main__":
    import argparse
    from pathlib import Path

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    directory = parser.parse_args().directory
    directory.mkdir(parents=True, exist_ok=True)
    for name, options in (("direct", {}), ("legacy", dict(legacy=True)), ("applied", dict(applied=True)),
                          ("legacy-applied", dict(legacy=True, applied=True)),
                          ("db", dict(db=True)), ("delayed", dict(delayed=True))):
        (directory / f"{name}.wav").write_bytes(wave(document(**options)))
    (directory / "reference.wav").write_bytes(reference())
    (directory / "timed.wav").write_bytes(wave(timed()))
    (directory / "expansion.wav").write_bytes(expansion())
