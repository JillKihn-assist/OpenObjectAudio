"""Reference gains from Python EAR for the 7.1.4 and 9.1.6 targets of OpenObjectAudio.

Layouts are built in the targets' channel order with their real positions:
7.1.4 is BS.2051 4+7+0 with U+045/U-045 at +-30 degrees; 9.1.6 adds M+060/M-060
and U+090/U-090 of 9+10+3. Prints JSON.
"""
import json
import subprocess

import attr
from ear.core import bs2051
from ear.core.geom import PolarPosition
from ear.core.layout import Layout
from ear.core.metadata_input import DirectSpeakersTypeMetadata, ExtraData, ObjectTypeMetadata
from ear.core.objectbased.gain_calc import GainCalc
from ear.core.direct_speakers.panner import DirectSpeakersPanner
from ear.fileio.adm.elements import (AudioBlockFormatDirectSpeakers, AudioBlockFormatObjects, BoundCoordinate,
                                     DirectSpeakerPolarPosition, ObjectPolarPosition)

j = bs2051.get_layout("4+7+0")
h = bs2051.get_layout("9+10+3")
d = bs2051.get_layout("4+5+0")


def channel(layout, name, position=None):
    c = next(c for c in layout.channels if c.name == name)
    if position is not None:
        c = attr.evolve(c, polar_position=PolarPosition(position[0], position[1], 1.0))
    return c


def layout_of(name, entries):
    return Layout(name=name, channels=[channel(*e) for e in entries])


TARGETS = {
    "7.1.4": layout_of("7.1.4", [(j, "M+030"), (j, "M-030"), (j, "M+000"), (j, "LFE1"), (j, "M+090"), (j, "M-090"),
                                 (j, "M+135"), (j, "M-135"), (j, "U+045", (30, 30)), (j, "U-045", (-30, 30)),
                                 (j, "U+135"), (j, "U-135")]),
    "9.1.6": layout_of("9.1.6", [(j, "M+030"), (j, "M-030"), (j, "M+000"), (j, "LFE1"), (j, "M+090"), (j, "M-090"),
                                 (j, "M+135"), (j, "M-135"), (h, "M+060"), (h, "M-060"), (j, "U+045", (30, 30)),
                                 (j, "U-045", (-30, 30)), (h, "U+090"), (h, "U-090"), (j, "U+135"), (j, "U-135")]),
    # 5.1.4 as OpenObjectAudio places it: BS.2051 4+5+0 with U+110/U-110 at +-135 degrees.
    "5.1.4": layout_of("5.1.4", [(d, "M+030"), (d, "M-030"), (d, "M+000"), (d, "LFE1"), (d, "M+110"), (d, "M-110"),
                                 (d, "U+030"), (d, "U-030"), (d, "U+110", (135, 30)), (d, "U-110", (-135, 30))]),
}
for t in TARGETS.values():
    t.check_positions(callback=lambda msg: (_ for _ in ()).throw(ValueError(msg)))

OBJECT_DIRECTIONS = [(0, 0), (15, 0), (45, 0), (75, 0), (100, 0), (160, 0), (180, 0), (-50, 0), (-120, 0),
                     (20, 15), (-75, 10), (60, 30), (110, 20), (-160, 45), (0, 30), (90, 60), (0, 90),
                     (30, -20), (-100, -45)]


def object_gains(layout, az, el):
    calc = GainCalc(layout.without_lfe)
    block = AudioBlockFormatObjects(position=ObjectPolarPosition(azimuth=az, elevation=el, distance=1.0))
    direct = list(calc.render(ObjectTypeMetadata(block_format=block, extra_data=ExtraData())).direct)
    out, k = [], 0
    for c in layout.channels:
        if c.is_lfe:
            out.append(0.0)
        else:
            out.append(float(direct[k]))
            k += 1
    return out


def direct_gains(layout, label, az, el):
    panner = DirectSpeakersPanner(layout)
    position = DirectSpeakerPolarPosition(bounded_azimuth=BoundCoordinate(float(az)),
                                          bounded_elevation=BoundCoordinate(float(el)),
                                          bounded_distance=BoundCoordinate(1.0))
    block = AudioBlockFormatDirectSpeakers(position=position, speakerLabel=[label])
    return [float(g) for g in panner.handle(DirectSpeakersTypeMetadata(block_format=block))]


BEDS = {
    "9.1.6": [("M+030", 30, 0), ("M-030", -30, 0), ("M+000", 0, 0), ("LFE1", 0, -30), ("M+090", 90, 0),
              ("M-090", -90, 0), ("M+135", 135, 0), ("M-135", -135, 0), ("M+060", 60, 0), ("M-060", -60, 0),
              ("U+045", 30, 30), ("U-045", -30, 30), ("U+090", 90, 30), ("U-090", -90, 30), ("U+135", 135, 30),
              ("U-135", -135, 30)],
}

result = {"ear": subprocess.check_output(["pip", "show", "ear"], text=True), "objects": {}, "direct": {}}
for name in ("7.1.4", "9.1.6"):
    result["objects"][name] = {f"{az},{el}": object_gains(TARGETS[name], az, el) for az, el in OBJECT_DIRECTIONS}
for source, bed in BEDS.items():
    for target in ("9.1.6", "7.1.4", "5.1.4"):
        result["direct"][f"{source}->{target}"] = {label: direct_gains(TARGETS[target], label, az, el)
                                                   for label, az, el in bed}
print(json.dumps(result, indent=1))
