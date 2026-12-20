# SPDX-License-Identifier: Apache-2.0
"""AC-4 Part 1 SIMPLE/ASF decoding on a serial worker."""
from __future__ import annotations

from array import array
import ctypes as C
from dataclasses import dataclass

from . import F64, U32
from ._pcm import BLOCK_FIELDS, CONFIG_FIELDS, _PcmReader, config_for, copy_pcm

_AC4_ASF_MULTICHANNEL = 2
_AC4_ASF_SEVEN_CHANNELS = 4
_LEGACY_MODES = {1: 0, 2: 1, 5: 3, 6: 4}
_SURROUND = ("L", "R", "C", "Ls", "Rs")
_SPEAKERS = {0: ("C",), 1: ("L", "R"), 3: _SURROUND, 4: _SURROUND + ("LFE",),
             5: _SURROUND + ("Lb", "Rb"), 6: _SURROUND + ("Lb", "Rb", "LFE"),
             7: _SURROUND + ("Lw", "Rw"), 8: _SURROUND + ("Lw", "Rw", "LFE"),
             9: _SURROUND + ("Tfl", "Tfr"), 10: _SURROUND + ("Tfl", "Tfr", "LFE")}


class Config(C.Structure):
    _fields_ = CONFIG_FIELDS


class Block(C.Structure):
    _fields_ = BLOCK_FIELDS + [
        ("frame_rate_index", U32), ("sequence_counter", U32), ("independent", U32),
        ("lookahead_access_units", U32), ("input_dialnorm_dbfs", F64), ("drc_present", U32),
        ("dialogue_present", U32), ("emdf_payloads", U32), ("reserved_after_emdf", U32),
        ("channel_mode", U32)]


@dataclass(frozen=True)
class Ac4Block:
    """One output AU. pcm owns frames * channels floats interleaved in speakers order."""

    epoch: int
    access_unit: int
    source_byte_offset: int
    start_sample: int
    sample_rate: int
    frames: int
    channels: int
    pcm: array
    source_bytes: int
    frame_rate_index: int
    sequence_counter: int
    independent: bool
    lookahead_access_units: int
    input_dialnorm_dbfs: float
    drc_present: bool
    dialogue_present: bool
    emdf_payloads: int
    channel_mode: int

    @property
    def speakers(self) -> tuple[str, ...]:
        """Channel identities in PCM order. LFE comes last when present."""
        return _SPEAKERS[self.channel_mode]


def _copy(block: Block) -> Ac4Block:
    # ABI 1.61/1.62 have exactly one layout for each supported output width.
    mode = (block.channel_mode if block.written_size >= Block.channel_mode.offset + Block.channel_mode.size
            else _LEGACY_MODES[block.channels])
    return Ac4Block(block.epoch, block.access_unit, block.source_byte_offset, block.start_sample,
                    block.sample_rate, block.frames, block.channels, copy_pcm(block), block.source_bytes,
                    block.frame_rate_index, block.sequence_counter, bool(block.independent),
                    block.lookahead_access_units, block.input_dialnorm_dbfs, bool(block.drc_present),
                    bool(block.dialogue_present), block.emdf_payloads, mode)


class Ac4Reader(_PcmReader[Ac4Block]):
    """Supply AC40/AC41 sync frame chunks or one raw_ac4_frame per MP4 sample."""

    def __init__(self, library, *, input_mode: str = "byte_stream", epoch: int = 0,
                 multichannel: bool = False, seven_channels: bool = False):
        config = config_for(Config, input_mode, epoch)
        if not isinstance(multichannel, bool):
            raise TypeError("multichannel must be a boolean")
        if not isinstance(seven_channels, bool):
            raise TypeError("seven_channels must be a boolean")
        feature = "ac4_asf"
        if seven_channels:
            config.required_flags = _AC4_ASF_SEVEN_CHANNELS
            feature = "ac4_asf_seven_channels"
        elif multichannel:
            config.required_flags = _AC4_ASF_MULTICHANNEL
            feature = "ac4_asf_multichannel"
        super().__init__(library, "ac4", feature, config, Block, _copy)
