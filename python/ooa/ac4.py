# SPDX-License-Identifier: Apache-2.0
"""AC-4 Part 1 SIMPLE/ASF decoding on a serial worker."""
from __future__ import annotations

from array import array
import ctypes as C
from dataclasses import dataclass
from typing import Iterable, Iterator

from . import (ACCESS_UNIT, BYTE_STREAM, END, F64, I64, NEED_INPUT, OK, OUT_HEADER, P, U32, U64,
               ClosedError, Error, _decoder_diagnostic, sized, unsigned)

_AC4_ASF_MULTICHANNEL = 2
_SPEAKERS = {1: ("C",), 2: ("L", "R"),
             5: ("L", "R", "C", "Ls", "Rs"), 6: ("L", "R", "C", "Ls", "Rs", "LFE")}


class Config(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("input_mode", U32), ("epoch", U64)]


class Block(C.Structure):
    _fields_ = OUT_HEADER + [
        ("epoch", U64), ("access_unit", U64), ("source_byte_offset", U64), ("start_sample", I64),
        ("sample_rate", U32), ("frames", U32), ("channels", U32), ("pcm", C.POINTER(C.c_float)),
        ("source_bytes", U32), ("frame_rate_index", U32), ("sequence_counter", U32), ("independent", U32),
        ("lookahead_access_units", U32), ("input_dialnorm_dbfs", F64), ("drc_present", U32),
        ("dialogue_present", U32), ("emdf_payloads", U32)]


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

    @property
    def speakers(self) -> tuple[str, ...]:
        """Channel identities in PCM order. The LFE channel in 5.1 comes last."""
        return _SPEAKERS[self.channels]


def _copy(block: Block) -> Ac4Block:
    pcm = array("f")
    pcm.frombytes(C.string_at(block.pcm, block.frames * block.channels * C.sizeof(C.c_float)))
    return Ac4Block(block.epoch, block.access_unit, block.source_byte_offset, block.start_sample,
                    block.sample_rate, block.frames, block.channels, pcm, block.source_bytes,
                    block.frame_rate_index, block.sequence_counter, bool(block.independent),
                    block.lookahead_access_units, block.input_dialnorm_dbfs, bool(block.drc_present),
                    bool(block.dialogue_present), block.emdf_payloads)


def _buffer(data):
    view = memoryview(data).cast("B")
    size = unsigned("byte_count", len(view), 32)
    return (C.c_ubyte * size).from_buffer_copy(view)


class Ac4Reader:
    """Supply AC40/AC41 sync frame chunks or one raw_ac4_frame per MP4 sample."""

    def __init__(self, library, *, input_mode: str = "byte_stream", epoch: int = 0,
                 multichannel: bool = False):
        self.library, self._handle = library, P()
        if input_mode not in ("byte_stream", "access_unit"):
            raise ValueError("input_mode must be byte_stream or access_unit")
        if not isinstance(multichannel, bool):
            raise TypeError("multichannel must be a boolean")
        config = sized(Config)
        config.input_mode = BYTE_STREAM if input_mode == "byte_stream" else ACCESS_UNIT
        config.epoch = unsigned("epoch", epoch, 64)
        config.required_flags = _AC4_ASF_MULTICHANNEL if multichannel else 0
        library.require("ac4_asf_multichannel" if multichannel else "ac4_asf")
        status = library.call("ac4_create", C.byref(config), C.byref(self._handle))
        if status != OK:
            raise Error("ac4_create", status)
        self.epoch = config.epoch
        self._pending = self._iterator = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    @property
    def closed(self) -> bool:
        return not self._handle

    def close(self) -> None:
        """Release the native reader. Previously returned blocks remain valid."""
        if self._handle:
            handle, self._handle = self._handle, P()
            self._pending = self._iterator = None
            self.library.call("ac4_destroy", handle)

    def _live(self):
        if not self._handle:
            raise ClosedError("AC-4 reader is closed")
        return self._handle

    def diagnostic(self) -> dict:
        return _decoder_diagnostic(self.library, "ac4_diagnostic", self._live())

    def _fail(self, operation, status):
        try:
            diagnostic = self.diagnostic()
            if diagnostic["status"] != status:
                diagnostic = None
        except Error:
            diagnostic = None
        raise Error(operation, status, diagnostic)

    def _push_at(self, buffer, offset):
        consumed, block = U32(), sized(Block)
        status = self.library.call("ac4_push", self._live(), C.byref(buffer, offset), len(buffer) - offset,
                                   C.byref(consumed), C.byref(block))
        if status not in (OK, NEED_INPUT):
            self._fail("ac4_push", status)
        return consumed.value, _copy(block) if status == OK else None

    def _pending_block(self):
        # decode() may be suspended with several sync frames left in the same chunk.
        while self._pending is not None:
            buffer, offset = self._pending
            self._pending = None
            used, block = self._push_at(buffer, offset)
            offset += used
            if offset < len(buffer):
                self._pending = buffer, offset
            if block is not None:
                return block
        return None

    def push(self, data: bytes | bytearray | memoryview) -> tuple[int, Ac4Block | None]:
        """Return (bytes consumed, block or None). Resubmit the unconsumed suffix."""
        block = self._pending_block()
        if block is not None:
            return 0, block
        return self._push_at(_buffer(data), 0)

    def finish(self) -> Ac4Block | int:
        """Return one remaining block per call, then ooa.END."""
        pending = self._pending_block()
        if pending is not None:
            return pending
        block = sized(Block)
        status = self.library.call("ac4_finish", self._live(), C.byref(block))
        if status == END:
            return END
        if status != OK:
            self._fail("ac4_finish", status)
        return _copy(block)

    def reset(self, *, epoch: int | None = None) -> None:
        """Discard buffered input, lookahead and history. Restart all clocks at zero."""
        if epoch is None:
            epoch = (self.epoch + 1) % (1 << 64)
        status = self.library.call("ac4_reset", self._live(), unsigned("epoch", epoch, 64))
        if status != OK:
            self._fail("ac4_reset", status)
        self.epoch = epoch
        self._pending = self._iterator = None

    def decode(self, chunks: Iterable[bytes], *, preroll: int = 0) -> Iterator[Ac4Block]:
        """Decode through EOF. Keep output AU numbers >= preroll on the original sample clock."""
        self._live()
        preroll = unsigned("preroll", preroll, 64)
        if self._iterator is not None:
            raise RuntimeError("a decode iterator is already active on this AC-4 reader")
        token = self._iterator = object()
        try:
            inputs = iter(chunks)
            while self._iterator is token:
                if self._pending is None:
                    try:
                        chunk = next(inputs)
                    except StopIteration:
                        break
                    self._pending = _buffer(chunk), 0
                block = self._pending_block()
                if block is not None and block.access_unit >= preroll:
                    yield block
            while self._iterator is token:
                block = self.finish()
                if block is END:
                    return
                if block.access_unit >= preroll:
                    yield block
        finally:
            if self._iterator is token:
                self._iterator = None
