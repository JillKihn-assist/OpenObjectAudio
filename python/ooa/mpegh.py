# SPDX-License-Identifier: Apache-2.0
"""MPEG-H LC frequency-domain speaker channels on a serial worker."""
from __future__ import annotations

from array import array
import ctypes as C
from dataclasses import dataclass

from . import ROLES, U32, U64, Speaker
from ._pcm import BLOCK_FIELDS, CONFIG_FIELDS, _PcmReader, buffer_for, config_for, copy_pcm
from .scene import Element, SceneFrame

_MPEGH_FD_BED = 2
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


class Block(C.Structure):
    _fields_ = BLOCK_FIELDS + [
        ("label", U64), ("independent", U32), ("preroll_count", U32), ("trim_start", U32), ("trim_end", U32),
        ("cicp_layout", U32), ("cicp_speakers", C.POINTER(U32)), ("speaker_roles", C.POINTER(U32))]


@dataclass(frozen=True)
class MpeghBlock:
    """One outer AU after MHAS trimming. cicp_layout is zero for an explicit speaker list.

    cicp_speakers and speakers identify each interleaved PCM channel by CICP index and name.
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

    def scene(self) -> SceneFrame | None:
        """Copy a retained block to one DirectSpeakers bed. Fully trimmed AUs have no scene."""
        if not self.frames:
            return None
        ids = tuple(i + 1 for i in self.cicp_speakers)
        channels = []
        for index, label in zip(self.cicp_speakers, self.speakers):
            role = _ROLES[label]
            position = None if index == 3 else (*_ANGLES[index], 1.)
            channels.append(Speaker(role, ROLES[role], 0, position))
        # In 7.1 with ±110° and a separate rear pair the surround feeds
        # occupy the side ports. Retain their actual source directions.
        labels = set(self.speakers)
        sides = {"Ls", "Rs", "Lb", "Rb"} <= labels and labels.isdisjoint(("Lss", "Rss"))
        bed = Element(1, "direct_speakers", ids, tuple(channels), surround_side_pair=sides)
        planes = tuple(self.pcm[i::self.channels] for i in range(self.channels))
        return SceneFrame(self.epoch, self.sample_rate, self.start_sample, self.frames,
                          (0, self.frames), ids, planes, (bed,))


def _copy(block: Block) -> MpeghBlock:
    fields = (block.epoch, block.access_unit, block.source_byte_offset, block.start_sample,
              block.sample_rate, block.frames, block.channels, copy_pcm(block), block.source_bytes,
              block.label, bool(block.independent), block.preroll_count, block.trim_start, block.trim_end)
    if block.written_size < Block.speaker_roles.offset + Block.speaker_roles.size:
        return MpeghBlock(*fields)  # ABI 1.63–1.69 deliver only CICP 2.
    indices = tuple(block.cicp_speakers[:block.channels])
    speakers = tuple(_LABELS[ROLES[role]] for role in block.speaker_roles[:block.channels])
    return MpeghBlock(*fields, block.cicp_layout, indices, speakers)


class MpeghReader(_PcmReader[MpeghBlock]):
    """Supply MHAS chunks, or pass the raw MPEG-H config and one bare mha1 AU per push.

    Start each epoch with an independent AU. Libraries with mpegh_fd_dependent
    retain decoding history across AUs, including those fully trimmed in MHAS.
    Window switching (mpegh_fd_short), KBD windows (mpegh_fd_kbd), temporal
    noise shaping (mpegh_fd_tns) and separate channel windows (mpegh_fd_separate)
    follow the bitstream automatically. Each channel delivers 1,024 samples
    per AU before trimming. The default accepts one stereo pair. Set bed=True
    to accept coded speaker beds and read each block's speakers in PCM order.
    """

    def __init__(self, library, *, input_mode: str = "byte_stream", epoch: int = 0,
                 raw_config: bytes | bytearray | memoryview | None = None, bed: bool = False):
        config = config_for(Config, input_mode, epoch)
        if not isinstance(bed, bool):
            raise TypeError("bed must be a boolean")
        if bed:
            config.required_flags = _MPEGH_FD_BED
        if raw_config is not None:
            data = buffer_for(raw_config)
            config.raw_config, config.raw_config_bytes = data, len(data)
        super().__init__(library, "mpegh", "mpegh_fd_bed" if bed else "mpegh_fd", config, Block, _copy)
