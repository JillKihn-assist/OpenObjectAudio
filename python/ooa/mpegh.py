# SPDX-License-Identifier: Apache-2.0
"""MPEG-H LC frequency-domain stereo decoding on a serial worker."""
from __future__ import annotations

from array import array
import ctypes as C
from dataclasses import dataclass

from . import U32, U64
from ._pcm import BLOCK_FIELDS, CONFIG_FIELDS, _PcmReader, buffer_for, config_for, copy_pcm


class Config(C.Structure):
    _fields_ = CONFIG_FIELDS + [("raw_config", C.POINTER(C.c_ubyte)), ("raw_config_bytes", U32)]


class Block(C.Structure):
    _fields_ = BLOCK_FIELDS + [
        ("label", U64), ("independent", U32), ("preroll_count", U32), ("trim_start", U32), ("trim_end", U32)]


@dataclass(frozen=True)
class MpeghBlock:
    """An outer AU after MHAS trimming. pcm owns the retained interleaved L,R floats."""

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

    @property
    def speakers(self) -> tuple[str, str]:
        return ("L", "R")


def _copy(block: Block) -> MpeghBlock:
    return MpeghBlock(block.epoch, block.access_unit, block.source_byte_offset, block.start_sample,
                      block.sample_rate, block.frames, block.channels, copy_pcm(block), block.source_bytes,
                      block.label, bool(block.independent), block.preroll_count, block.trim_start, block.trim_end)


class MpeghReader(_PcmReader[MpeghBlock]):
    """Supply MHAS chunks, or pass the raw MPEG-H config and one bare mha1 AU per push.

    Start each epoch with an independent AU. Libraries with mpegh_fd_dependent
    retain decoding history across AUs, including those fully trimmed in MHAS.
    Window switching (mpegh_fd_short), KBD windows (mpegh_fd_kbd), temporal
    noise shaping (mpegh_fd_tns) and separate channel windows (mpegh_fd_separate)
    follow the bitstream automatically. Both channels deliver 1,024 samples
    per AU before trimming, even when only one uses eight short transforms.
    """

    def __init__(self, library, *, input_mode: str = "byte_stream", epoch: int = 0,
                 raw_config: bytes | bytearray | memoryview | None = None):
        config = config_for(Config, input_mode, epoch)
        if raw_config is not None:
            data = buffer_for(raw_config)
            config.raw_config, config.raw_config_bytes = data, len(data)
        super().__init__(library, "mpegh", "mpegh_fd", config, Block, _copy)
