# SPDX-License-Identifier: Apache-2.0
"""Mono BW64 with timed Cartesian DirectSpeakers blocks on an authored pack."""
from dataclasses import dataclass
from xml.etree import ElementTree as ET

from .adm_matrix import _bw64, _scene


@dataclass(frozen=True)
class Block:
    position: tuple
    labels: tuple = ()
    bounds: tuple = ()  # (axis, min or max, value)
    locks: tuple = ()  # (axis, edge)
    gain: float = 1
    jump: bool = False


LENGTH = 13
OBJECT_GAIN = .5

# The first matching label and the LFE classification both override the position.
ROUTES = (
    Block((-1, 1, 0), ("local", "urn:itu:bs:2051:0:speaker:M-030", "M+030"), gain=.75),
    Block((1, 1, 0), ("M+090",)),
    Block((-1, -1, 0), ("local",), gain=.25),
    Block((-1, 0, 1)),
    Block((.375, .625, .25)),
    Block((-1, 1, -1)),
    Block((1, 1, 0), ("LFE",)),
    Block((1, 1, 0), ("urn:itu:bs:2051:0:speaker:LFEL",), gain=.5),
    Block((1, 1, 0), ("M-030", "LFER")),
    Block((1, 1, 0), ("M+060", "U-090", "U+030")),
    Block((0, 0, 0)),
    Block((-1.25, .25, -.375)),
)

# Six explicit limits, one-sided limits, absolute coordinate and distance
# tolerances on either side of 1e-5, and no candidate on the requested row.
BOUNDS = (
    Block((-.75, .375, .125), bounds=(("X", "min", -1), ("X", "max", 1),
                                     ("Y", "min", -1), ("Y", "max", 1),
                                     ("Z", "min", 0), ("Z", "max", 1))),
    Block((.25, -.75, .625), bounds=(("X", "max", 1), ("Y", "min", -1), ("Z", "max", 1))),
    Block((-.25, 1, 0), bounds=(("X", "min", -.999995),)),
    Block((-.25, 1, 0), bounds=(("X", "min", -.99998),)),
    Block((-.5, 1, 0), bounds=(("X", "min", -1), ("X", "max", 0))),
    Block((-.500004, 1, 0), bounds=(("X", "min", -1), ("X", "max", 0))),
    Block((-.50001, 1, 0), bounds=(("X", "min", -1), ("X", "max", 0))),
    Block((.25, .5, 0), bounds=(("X", "max", 1),)),
)

SCREEN = (
    Block((.5, 1, .25), locks=(("X", "left"), ("Z", "top"))),
    Block((-.75, 1, 0), bounds=(("X", "min", -1), ("X", "max", 0)), locks=(("X", "right"),)),
    Block((.5, 1, .25), ("M-030",), locks=(("X", "left"), ("Z", "top"))),
)


def sample(i):
    return (-1) ** i * (128 + i) / 512


def wave(blocks, *, low=None, high=None):
    root = _scene(("AC_00011001",), "AP_00011001")
    if any(block.jump for block in blocks):
        root.set("version", "ITU-R_BS.2076-3")
    ET.SubElement(root.find("audioObject"), "gain").text = str(OBJECT_GAIN)
    pack = ET.SubElement(root, "audioPackFormat", audioPackFormatID="AP_00011001",
                         audioPackFormatName="Mono", typeLabel="0001")
    ET.SubElement(pack, "audioChannelFormatIDRef").text = "AC_00011001"
    channel = ET.SubElement(root, "audioChannelFormat", audioChannelFormatID="AC_00011001",
                            audioChannelFormatName="Cube", typeLabel="0001")
    for band, value in (("lowPass", low), ("highPass", high)):
        if value is not None:
            ET.SubElement(channel, "frequency", typeDefinition=band).text = str(value)
    for i, spec in enumerate(blocks):
        block = ET.SubElement(channel, "audioBlockFormat", audioBlockFormatID=f"AB_00011001_{i + 1:08X}",
                              rtime=f"00:00:00.{i * LENGTH:05}S48000", duration=f"00:00:00.{LENGTH:05}S48000")
        for label in spec.labels:
            ET.SubElement(block, "speakerLabel").text = label
        locks = dict(spec.locks)
        for axis, value in zip("XYZ", spec.position):
            coord = ET.SubElement(block, "position", coordinate=axis)
            coord.text = str(value)
            if axis in locks:
                coord.set("screenEdgeLock", locks[axis])
        for axis, kind, value in spec.bounds:
            ET.SubElement(block, "position", coordinate=axis, bound=kind).text = str(value)
        ET.SubElement(block, "gain").text = str(spec.gain)
        if spec.jump:
            ET.SubElement(block, "jumpPosition", interpolationLength="7S48000").text = "1"
    samples = tuple((sample(i),) for i in range(LENGTH * len(blocks)))
    return _bw64(root, 16, (0,), (0,), samples)
