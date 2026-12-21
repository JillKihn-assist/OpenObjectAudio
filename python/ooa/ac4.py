# SPDX-License-Identifier: Apache-2.0
"""AC-4 ASF channels, direct objects and A-JOC on a serial worker."""
from __future__ import annotations

from array import array
import ctypes as C
from dataclasses import dataclass
from functools import partial
from typing import Iterable, Iterator

from . import F64, FEATURES, U32, unsigned
from ._pcm import BLOCK_FIELDS, CONFIG_FIELDS, _PcmReader, config_for, copy_pcm

_AC4_ASF_MULTICHANNEL = 2
_AC4_ASF_SEVEN_CHANNELS = 4
_AC4_DIRECT_OBJECTS = 8
_AC4_BIND_OAMD = 16
_AC4_DIRECT_QMF = 4096
_AC4_BIND_ZONES = 8192
_AC4_BIND_DIVERGENCE = 16384
_AC4_HFR = 32768
_AC4_PRESENTATION_INDEX = 65536
_AC4_PRESENTATION_ID = 131072
_AC4_AJOC_RATES = 256
_AC4_AJOC_QIN_ORDER = 2048
_AJOC_MODES = {"core": (32, "ac4_ajoc_core"), "objects": (64, "ac4_ajoc_objects"),
               "wet": (128, "ac4_ajoc_wet"), "adaptive": (512, "ac4_ajoc_adaptive"),
               "adaptive_core": (1024, "ac4_ajoc_adaptive_core")}
_OBJECT_MODE = 0xffffffff
_OBJECT_MODE_LFE_FIRST = 0xfffffffe
_LEGACY_MODES = {1: 0, 2: 1, 5: 3, 6: 4}
_SURROUND = ("L", "R", "C", "Ls", "Rs")
_SPEAKERS = {_OBJECT_MODE: (), _OBJECT_MODE_LFE_FIRST: (), 0: ("C",), 1: ("L", "R"),
             3: _SURROUND, 4: _SURROUND + ("LFE",),
             5: _SURROUND + ("Lb", "Rb"), 6: _SURROUND + ("Lb", "Rb", "LFE"),
             7: _SURROUND + ("Lw", "Rw"), 8: _SURROUND + ("Lw", "Rw", "LFE"),
             9: _SURROUND + ("Tfl", "Tfr"), 10: _SURROUND + ("Tfl", "Tfr", "LFE")}


class Config(C.Structure):
    _fields_ = CONFIG_FIELDS + [("presentation", U32)]


class ObjectUpdate(C.Structure):
    _fields_ = [("signal_index", U32), ("sample_offset", U32), ("ramp_samples", U32), ("active", U32),
                ("gain", F64), ("priority", F64), ("x", F64), ("y", F64), ("z", F64)]


class Zone(C.Structure):
    _fields_ = [("zone_mask", U32), ("elevation", U32), ("snap", U32)]


class Block(C.Structure):
    _fields_ = BLOCK_FIELDS + [
        ("frame_rate_index", U32), ("sequence_counter", U32), ("independent", U32),
        ("lookahead_access_units", U32), ("input_dialnorm_dbfs", F64), ("drc_present", U32),
        ("dialogue_present", U32), ("emdf_payloads", U32), ("reserved_after_emdf", U32),
        ("channel_mode", U32), ("reserved_after_channel_mode", U32), ("object_update_count", U32),
        ("object_updates", C.POINTER(ObjectUpdate)), ("object_zones", C.POINTER(Zone)),
        ("object_divergence", C.POINTER(F64)), ("rate_fraction", U32), ("audio_frame_rate_index", U32),
        ("presentation_index", U32), ("presentation_count", U32), ("presentation_id", U32),
        ("presentation_id_present", U32)]


@dataclass(frozen=True)
class Ac4ObjectUpdate:
    """OAMD state for one signal, timed relative to its block. Ignore x, y, z for LFE."""

    signal_index: int
    sample_offset: int
    ramp_samples: int
    active: bool
    gain: float
    priority: float
    x: float
    y: float
    z: float
    zone_mask: int = 0
    elevation: bool = True
    snap: bool = False
    divergence: float = 0.0


@dataclass(frozen=True)
class Ac4Block:
    """One audio frame. pcm owns frames * channels floats in speaker or object order.

    rate_fraction counts transmission AUs in this block. access_unit,
    source_byte_offset, sequence_counter, frame_rate_index and independent
    describe the first AU. independent reports its global I-frame flag.
    A selected presentation can start independently even if another
    needs earlier AUs. source_bytes covers all of them. The audio clock
    uses audio_frame_rate_index. lookahead_access_units bounds steady-state
    read-ahead in transmission AUs after the first. Splices and finish
    can deliver earlier. presentation_index and presentation_count refer
    to the first AU's TOC. presentation_id is None for an anonymous entry
    or a library older than ABI 1.85.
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
    frame_rate_index: int
    sequence_counter: int
    independent: bool
    lookahead_access_units: int
    input_dialnorm_dbfs: float
    drc_present: bool
    dialogue_present: bool
    emdf_payloads: int
    channel_mode: int
    object_updates: tuple[Ac4ObjectUpdate, ...] = ()
    oamd_bound: bool = False
    rate_fraction: int = 1
    audio_frame_rate_index: int | None = None
    presentation_index: int = 0
    presentation_count: int = 1
    presentation_id: int | None = None

    def __post_init__(self):
        # Blocks constructed with the original positional arguments use one clock.
        if self.audio_frame_rate_index is None:
            object.__setattr__(self, "audio_frame_rate_index", self.frame_rate_index)

    @property
    def speakers(self) -> tuple[str, ...]:
        """Speaker identities in PCM order, or an empty tuple for object signals."""
        return _SPEAKERS[self.channel_mode]

    @property
    def object_count(self) -> int:
        """Number of object signals, including any leading LFE. Zero for speaker channels."""
        return self.channels if self.channel_mode in (_OBJECT_MODE, _OBJECT_MODE_LFE_FIRST) else 0

    @property
    def lfe_first(self) -> bool:
        """True for an object block whose signal 0 carries a dedicated LFE."""
        return self.channel_mode == _OBJECT_MODE_LFE_FIRST


def _updates(block: Block):
    zones = (block.written_size >= Block.object_zones.offset + Block.object_zones.size and block.object_zones)
    divergence = (block.written_size >= Block.object_divergence.offset + Block.object_divergence.size
                  and block.object_divergence)
    for i in range(block.object_update_count):
        u = block.object_updates[i]
        z = zones[i] if zones else Zone(0, 1, 0)
        yield Ac4ObjectUpdate(u.signal_index, u.sample_offset, u.ramp_samples, bool(u.active),
                              u.gain, u.priority, u.x, u.y, u.z, z.zone_mask, bool(z.elevation), bool(z.snap),
                              divergence[i] if divergence else 0.0)


def _copy(block: Block, *, oamd_bound: bool) -> Ac4Block:
    # ABI 1.61/1.62 have exactly one layout for each supported output width.
    mode = (block.channel_mode if block.written_size >= Block.channel_mode.offset + Block.channel_mode.size
            else _LEGACY_MODES[block.channels])
    updates = tuple(_updates(block)) if oamd_bound else ()
    has_clocks = block.written_size >= Block.audio_frame_rate_index.offset + Block.audio_frame_rate_index.size
    has_presentation = block.written_size >= Block.presentation_id_present.offset + Block.presentation_id_present.size
    return Ac4Block(block.epoch, block.access_unit, block.source_byte_offset, block.start_sample,
                    block.sample_rate, block.frames, block.channels, copy_pcm(block), block.source_bytes,
                    block.frame_rate_index, block.sequence_counter, bool(block.independent),
                    block.lookahead_access_units, block.input_dialnorm_dbfs, bool(block.drc_present),
                    bool(block.dialogue_present), block.emdf_payloads, mode, updates, oamd_bound,
                    block.rate_fraction if has_clocks else 1, block.audio_frame_rate_index if has_clocks else None,
                    block.presentation_index if has_presentation else 0,
                    block.presentation_count if has_presentation else 1,
                    block.presentation_id if has_presentation and block.presentation_id_present else None)


class Ac4Reader(_PcmReader[Ac4Block]):
    """Supply AC40/AC41 sync frame chunks or one raw_ac4_frame per MP4 sample.

    For A-JOC, choose the 5.0/5.1 downmix ('core') or reconstructed objects
    with bound OAMD. 'objects' accepts dry matrices on a 5.0 downmix. 'wet'
    also accepts decorrelated contributions and 5.1 downmixes with LFE.
    'adaptive' requires an adaptive downmix and supports both dry and wet
    reconstruction (ABI 1.72). Leave the other signal options disabled.
    Object reconstruction modes automatically enable frame
    rate indices 0–12 when the library reports "ac4_ajoc_rates" (ABI 1.68).
    'adaptive_core' delivers the downmix with its own OAMD on the same
    clock at all rates. Set qin_order=True to bind four or more full-band
    signals in matrix input order (ABI 1.73).
    With direct_objects=True, add direct_qmf=True for the same QMF clock
    as A-JOC, with or without separate OAMD (ABI 1.75).
    With ac4_oamd_precision (ABI 1.79), fine positions are applied
    automatically to bound OAMD coordinates, in the same room units.
    With bound objects, set bind_zones=True (ABI 1.80) to receive
    zone_mask, elevation and snap for each update. Without it, active
    points must use the unrestricted speaker set and no snap.
    Set bind_divergence=True (ABI 1.82) to receive divergence in [0, 1]
    for each update. This also enables bind_zones.
    Set hfr=True (ABI 1.84) with direct_objects or any A-JOC mode to
    accept audio frames spanning 2 or 4 transmission AUs. Each push
    still consumes at most one AU. Ordinary frames use rate_fraction=1.
    Set presentation_index to a zero-based TOC position or presentation_id
    to a unique signalled ID for channels, direct objects or A-JOC (ABI 1.85).
    The default requires a single presentation. Reset preserves the selector.
    QMF processing can delay up to three audio frames. Call finish() until
    ooa.END or use decode() to drain all remaining blocks.
    """

    def __init__(self, library, *, input_mode: str = "byte_stream", epoch: int = 0,
                 multichannel: bool = False, seven_channels: bool = False,
                 direct_objects: bool = False, bind_oamd: bool = False, ajoc: str | None = None,
                 qin_order: bool = False, direct_qmf: bool = False, bind_zones: bool = False,
                 bind_divergence: bool = False, hfr: bool = False,
                 presentation_index: int | None = None, presentation_id: int | None = None):
        config = config_for(Config, input_mode, epoch)
        for name, value in (("multichannel", multichannel), ("seven_channels", seven_channels),
                            ("direct_objects", direct_objects), ("bind_oamd", bind_oamd),
                            ("qin_order", qin_order), ("direct_qmf", direct_qmf), ("bind_zones", bind_zones),
                            ("bind_divergence", bind_divergence), ("hfr", hfr)):
            if not isinstance(value, bool):
                raise TypeError(f"{name} must be a boolean")
        if direct_qmf and not direct_objects:
            raise ValueError("direct_qmf requires direct_objects")
        if qin_order and ajoc != "adaptive_core":
            raise ValueError("qin_order requires ajoc='adaptive_core'")
        feature = "ac4_asf"
        if ajoc is not None:
            if not isinstance(ajoc, str):
                raise TypeError("ajoc must be a string or None")
            if ajoc not in _AJOC_MODES:
                raise ValueError(f"ajoc must be one of {', '.join(_AJOC_MODES)}")
            if multichannel or seven_channels or direct_objects or bind_oamd:
                raise ValueError("ajoc is mutually exclusive with channel, direct_objects and bind_oamd options")
            config.required_flags, feature = _AJOC_MODES[ajoc]
            if qin_order:
                config.required_flags |= _AC4_AJOC_QIN_ORDER
            if ajoc in ("objects", "wet", "adaptive") and library._capability(FEATURES.index("ac4_ajoc_rates")).supported:
                config.required_flags |= _AC4_AJOC_RATES
        elif bind_oamd and not direct_objects:
            raise ValueError("bind_oamd requires direct_objects")
        elif direct_objects:
            if multichannel or seven_channels:
                raise ValueError("direct_objects is mutually exclusive with multichannel and seven_channels")
            config.required_flags = _AC4_DIRECT_OBJECTS
            feature = "ac4_direct_objects"
            if bind_oamd:
                config.required_flags |= _AC4_BIND_OAMD
                feature = "ac4_oamd"
            if direct_qmf:
                config.required_flags |= _AC4_DIRECT_QMF
                feature = "ac4_direct_qmf"
        elif seven_channels:
            config.required_flags = _AC4_ASF_SEVEN_CHANNELS
            feature = "ac4_asf_seven_channels"
        elif multichannel:
            config.required_flags = _AC4_ASF_MULTICHANNEL
            feature = "ac4_asf_multichannel"
        if presentation_index is not None and presentation_id is not None:
            raise ValueError("presentation_index and presentation_id are mutually exclusive")
        if presentation_index is not None or presentation_id is not None:
            if presentation_index is not None:
                config.presentation = unsigned("presentation_index", presentation_index, 32)
                config.required_flags |= _AC4_PRESENTATION_INDEX
            else:
                config.presentation = unsigned("presentation_id", presentation_id, 32)
                config.required_flags |= _AC4_PRESENTATION_ID
            library.require("ac4_presentation")
        if hfr:
            if not direct_objects and ajoc is None:
                raise ValueError("hfr requires direct_objects or ajoc")
            library.require("ac4_hfr")
            config.required_flags |= _AC4_HFR
        bound = bind_oamd or ajoc not in (None, "core")
        if bind_zones or bind_divergence:
            if not bound:
                raise ValueError("bind_zones and bind_divergence require bound direct or A-JOC objects")
            if bind_divergence:
                library.require("ac4_oamd_divergence")
                config.required_flags |= _AC4_BIND_DIVERGENCE
            library.require("ac4_oamd_zones")
            config.required_flags |= _AC4_BIND_ZONES
        super().__init__(library, "ac4", feature, config, Block, partial(_copy, oamd_bound=bound))

    def decode(self, chunks: Iterable[bytes], *, preroll: int = 0) -> Iterator[Ac4Block]:
        """Skip the first preroll audio frames since create/reset, preserving all clocks."""
        # The base reader validates preroll and skips early transmission AUs.
        # The fraction is constant within an epoch, including across splices.
        for block in super().decode(chunks, preroll=preroll):
            if block.access_unit // block.rate_fraction >= preroll:
                yield block
