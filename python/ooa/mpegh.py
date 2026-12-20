# SPDX-License-Identifier: Apache-2.0
"""MPEG-H LC frequency-domain speaker channels, objects and ambient HOA on a serial worker."""
from __future__ import annotations

from array import array
import ctypes as C
from dataclasses import dataclass

from . import F64, ROLES, U32, U64, Speaker
from ._pcm import BLOCK_FIELDS, CONFIG_FIELDS, _PcmReader, buffer_for, config_for, copy_pcm
from .scene import Element, Endpoint, ExtentStruct, HOA_NORMALIZATIONS, HoaComponent, SceneFrame, Update

_MPEGH_FD_BED = 2
_MPEGH_FD_OBJECTS = 4
_MPEGH_FD_SPREAD = 8
_MPEGH_FD_HOA = 32
_OBJECT_ID_BASE = 0x100  # Bed signal IDs are CICP speaker indices plus one.
_LABELS = {"front_left": "L", "front_right": "R", "centre": "C", "lfe": "LFE",
           "surround_left": "Ls", "surround_right": "Rs", "side_left": "Lss", "side_right": "Rss",
           "rear_left": "Lb", "rear_right": "Rb", "back_centre": "BC", "wide_left": "Lw", "wide_right": "Rw",
           "top_front_left": "Tfl", "top_front_right": "Tfr", "top_front_centre": "Tfc",
           "top_side_left": "Tsl", "top_side_right": "Tsr", "top_centre": "TC",
           "top_rear_left": "Tbl", "top_rear_right": "Tbr", "top_rear_centre": "Tbc"}
_ROLES = {label: ROLES.index(name) for name, label in _LABELS.items()}

# ISO/IEC 23008-3 Table 183. The role alone cannot distinguish U±110
# from U±135 or M±135 from M±150 when adapting to another layout.
_ANGLES = {
    0: (30, 0), 1: (-30, 0), 2: (0, 0), 4: (110, 0), 5: (-110, 0),
    8: (135, 0), 9: (-135, 0), 10: (180, 0), 13: (90, 0), 14: (-90, 0),
    15: (60, 0), 16: (-60, 0), 17: (30, 35), 18: (-30, 35), 19: (0, 35),
    20: (135, 35), 21: (-135, 35), 22: (180, 35), 23: (90, 35), 24: (-90, 35),
    25: (0, 90), 30: (110, 35), 31: (-110, 35), 41: (150, 0), 42: (-150, 0),
}


class Config(C.Structure):
    _fields_ = CONFIG_FIELDS + [("raw_config", C.POINTER(C.c_ubyte)), ("raw_config_bytes", U32)]


class ObjectPoint(C.Structure):
    _fields_ = [("azimuth", F64), ("elevation", F64), ("radius", F64), ("gain", F64)]


class ObjectUpdate(C.Structure):
    _fields_ = [("signal_index", U32), ("begin_sample", U32), ("end_sample", U32),
                ("first", ObjectPoint), ("last", ObjectPoint)]


class ObjectSpread(C.Structure):
    _fields_ = [("first", ExtentStruct), ("last", ExtentStruct)]


class Block(C.Structure):
    _fields_ = BLOCK_FIELDS + [
        ("label", U64), ("independent", U32), ("preroll_count", U32), ("trim_start", U32), ("trim_end", U32),
        ("cicp_layout", U32), ("cicp_speakers", C.POINTER(U32)), ("speaker_roles", C.POINTER(U32)),
        ("object_count", U32), ("object_update_count", U32), ("object_updates", C.POINTER(ObjectUpdate)),
        ("uniform_spread", U32), ("reserved_after_spread", U32), ("object_spreads", C.POINTER(ObjectSpread)),
        ("hoa_order", U32), ("hoa_normalization", U32)]


@dataclass(frozen=True)
class MpeghObjectPoint:
    """OAM endpoint. Angles are in degrees, positive left and up. Radius and gain are linear."""

    azimuth: float
    elevation: float
    radius: float
    gain: float

    # OAM half-angles in degrees and linear depth. Uniform OAM carries only width.
    spread: tuple[float, float, float] = (0., 0., 0.)

    def _endpoint(self, uniform: bool | None) -> Endpoint:
        width, height, depth = self.spread
        # ADM extent uses full angular widths. Keep the point projection at unit radius.
        extent = (2*width, 2*(width if uniform else height), depth)
        return Endpoint((self.azimuth, self.elevation, 1.), self.gain, extent)


@dataclass(frozen=True)
class MpeghObjectUpdate:
    """One object's ramp over [begin_sample, end_sample) in the untrimmed 1,024-sample AU.

    signal_index is the zero-based interleaved PCM index, including any preceding bed.
    For retained sample j, interpolate the two speaker gain vectors at
    (trim_start + j - begin_sample + 1) / (end_sample - begin_sample).
    """

    signal_index: int
    begin_sample: int
    end_sample: int
    first: MpeghObjectPoint
    last: MpeghObjectPoint


@dataclass(frozen=True)
class MpeghBlock:
    """One outer AU with trimmed PCM and the original object updates, even after a full trim.

    cicp_speakers and speakers identify the leading bed channels by CICP index and name.
    cicp_layout is zero for an explicit speaker list or an object-only AU. Dry object
    signals follow the bed in the interleaved PCM. HOA mode has no bed or objects.
    Its four interleaved coefficients follow ACN order (W, Y, Z, X).
    """

    epoch: int
    access_unit: int
    source_byte_offset: int
    start_sample: int
    sample_rate: int
    frames: int
    channels: int
    pcm: array
    source_bytes: int
    label: int
    independent: bool
    preroll_count: int
    trim_start: int
    trim_end: int
    cicp_layout: int = 2
    cicp_speakers: tuple[int, ...] = (0, 1)
    speakers: tuple[str, ...] = ("L", "R")
    object_count: int = 0
    object_updates: tuple[MpeghObjectUpdate, ...] = ()
    uniform_spread: bool | None = None
    hoa_order: int = 0
    hoa_normalization: str | None = None

    @property
    def bed_channels(self) -> int:
        return 0 if self.hoa_order else self.channels - self.object_count

    def _bed(self, ids: tuple[int, ...]) -> Element:
        channels = []
        for index, label in zip(self.cicp_speakers, self.speakers):
            role = _ROLES[label]
            position = None if index == 3 else (*_ANGLES[index], 1.)
            channels.append(Speaker(role, ROLES[role], 0, position))
        # In 7.1 with ±110° and a separate rear pair the surround feeds
        # occupy the side ports. Retain their actual source directions.
        labels = set(self.speakers)
        sides = {"Ls", "Rs", "Lb", "Rb"} <= labels and labels.isdisjoint(("Lss", "Rss"))
        return Element(1, "direct_speakers", ids, tuple(channels), surround_side_pair=sides)

    def _motions(self, ids: tuple[int, ...]) -> tuple[Update, ...]:
        # OAM reaches the target on the final sample of each interval. Anchor
        # both ends one sample earlier to retain that phase through a trim.
        origin = self.start_sample - self.trim_start - 1
        initial, updates = {}, []
        for u in self.object_updates:
            begin, end = origin + u.begin_sample, origin + u.end_sample
            if begin >= self.start_sample + self.frames:
                break
            element = ids[u.signal_index]
            at_start = begin <= self.start_sample
            motion = Update(element, "adm_polar", "initial" if at_start else "update", begin, end,
                            u.first._endpoint(self.uniform_spread), u.last._endpoint(self.uniform_spread), begin, end)
            if at_start:
                initial[element] = motion
            else:
                updates.append(motion)
        return (*initial.values(), *updates)

    def scene(self) -> SceneFrame | None:
        """Copy the retained bed, objects or sound field to an OOA scene. Fully trimmed AUs have no scene.

        OOA interpolates speaker gains between unit-distance polar endpoints. The original
        radius remains available in object_updates. PCM carries the dry object signals.
        """
        if not self.frames:
            return None
        planes = tuple(self.pcm[i::self.channels] for i in range(self.channels))
        if self.hoa_order:
            ids = tuple(range(1, self.channels + 1))
            components = tuple(HoaComponent(n, m) for n in range(self.hoa_order + 1) for m in range(-n, n+1))
            field = Element(1, "hoa", ids, (), hoa_components=components, hoa_normalization=self.hoa_normalization)
            return SceneFrame(self.epoch, self.sample_rate, self.start_sample, self.frames,
                              (0, self.frames), ids, planes, (field,), ())
        bed_ids = tuple(i + 1 for i in self.cicp_speakers)
        object_ids = tuple(_OBJECT_ID_BASE + i for i in range(self.object_count))
        ids = bed_ids + object_ids
        elements = [self._bed(bed_ids)] if bed_ids else []
        elements.extend(Element(i, "object", (i,), ()) for i in object_ids)
        return SceneFrame(self.epoch, self.sample_rate, self.start_sample, self.frames,
                          (0, self.frames), ids, planes, tuple(elements), self._motions(ids))


def _point(p: ObjectPoint, extent: ExtentStruct | None) -> MpeghObjectPoint:
    spread = (extent.width, extent.height, extent.depth) if extent is not None else (0., 0., 0.)
    return MpeghObjectPoint(p.azimuth, p.elevation, p.radius, p.gain, spread)


def _copy(block: Block) -> MpeghBlock:
    fields = (block.epoch, block.access_unit, block.source_byte_offset, block.start_sample,
              block.sample_rate, block.frames, block.channels, copy_pcm(block), block.source_bytes,
              block.label, bool(block.independent), block.preroll_count, block.trim_start, block.trim_end)
    if block.written_size < Block.speaker_roles.offset + Block.speaker_roles.size:
        return MpeghBlock(*fields)  # ABI 1.63–1.69 deliver only CICP 2.
    if block.written_size >= Block.hoa_normalization.offset + Block.hoa_normalization.size and block.hoa_order:
        return MpeghBlock(*fields, 0, (), (), hoa_order=block.hoa_order,
                          hoa_normalization=HOA_NORMALIZATIONS[block.hoa_normalization])
    objects, updates, uniform = 0, (), None
    if block.written_size >= Block.object_updates.offset + Block.object_updates.size and block.object_count:
        objects = block.object_count
        if block.written_size >= Block.object_spreads.offset + Block.object_spreads.size and block.object_spreads:
            uniform = bool(block.uniform_spread)
        updates = tuple(MpeghObjectUpdate(u.signal_index, u.begin_sample, u.end_sample,
                                          _point(u.first, block.object_spreads[i].first if uniform is not None else None),
                                          _point(u.last, block.object_spreads[i].last if uniform is not None else None))
                        for i, u in enumerate(block.object_updates[:block.object_update_count]))
    bed = range(block.channels - objects)
    indices = tuple(block.cicp_speakers[i] for i in bed)
    speakers = tuple(_LABELS[ROLES[block.speaker_roles[i]]] for i in bed)
    return MpeghBlock(*fields, block.cicp_layout, indices, speakers, objects, updates, uniform)


class MpeghReader(_PcmReader[MpeghBlock]):
    """Supply MHAS chunks, or pass the raw MPEG-H config and one bare mha1 AU per push.

    Start each epoch with an independent AU. Libraries with mpegh_fd_dependent
    retain decoding history across AUs, including those fully trimmed in MHAS.
    Window switching (mpegh_fd_short), KBD windows (mpegh_fd_kbd), temporal
    noise shaping (mpegh_fd_tns) and separate channel windows (mpegh_fd_separate)
    follow the bitstream automatically. Each channel delivers 1,024 samples
    per AU before trimming. The default accepts one stereo pair. Use bed=True
    for a coded speaker bed or objects=True for low-delay point objects with
    an optional preceding speaker bed. Add spread=True to decode OAM spread
    and project it onto the polar extents of the output scene. Use hoa=True
    alone for one first-order ACN/N3D sound field.
    """

    def __init__(self, library, *, input_mode: str = "byte_stream", epoch: int = 0,
                 raw_config: bytes | bytearray | memoryview | None = None,
                 bed: bool = False, objects: bool = False, spread: bool = False, hoa: bool = False):
        config = config_for(Config, input_mode, epoch)
        for name, value in (("bed", bed), ("objects", objects), ("spread", spread), ("hoa", hoa)):
            if not isinstance(value, bool):
                raise TypeError(f"{name} must be a boolean")
        if bed + objects + hoa > 1:
            raise ValueError("bed, objects and hoa are mutually exclusive")
        if spread and not objects:
            raise ValueError("spread requires objects=True")
        feature = "mpegh_fd"
        if hoa:
            config.required_flags, feature = _MPEGH_FD_HOA, "mpegh_fd_hoa"
        elif bed:
            config.required_flags, feature = _MPEGH_FD_BED, "mpegh_fd_bed"
        elif spread:
            config.required_flags, feature = _MPEGH_FD_OBJECTS | _MPEGH_FD_SPREAD, "mpegh_fd_spread"
        elif objects:
            config.required_flags, feature = _MPEGH_FD_OBJECTS, "mpegh_fd_objects"
        if raw_config is not None:
            data = buffer_for(raw_config)
            config.raw_config, config.raw_config_bytes = data, len(data)
        super().__init__(library, "mpegh", feature, config, Block, _copy)
