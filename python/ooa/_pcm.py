# SPDX-License-Identifier: Apache-2.0
"""Worker-serial readers whose C APIs deliver borrowed interleaved PCM per AU."""
from __future__ import annotations

from array import array
import ctypes as C
from typing import Generic, Iterable, Iterator, TypeVar

from . import (ACCESS_UNIT, BYTE_STREAM, END, I64, NEED_INPUT, OK, OUT_HEADER, P, U32, U64,
               ClosedError, Error, _decoder_diagnostic, sized, unsigned)

CONFIG_FIELDS = [("struct_size", U32), ("required_flags", U32), ("input_mode", U32), ("epoch", U64)]
BLOCK_FIELDS = OUT_HEADER + [
    ("epoch", U64), ("access_unit", U64), ("source_byte_offset", U64), ("start_sample", I64),
    ("sample_rate", U32), ("frames", U32), ("channels", U32), ("pcm", C.POINTER(C.c_float)),
    ("source_bytes", U32)]


def config_for(kind, input_mode: str, epoch: int):
    if input_mode not in ("byte_stream", "access_unit"):
        raise ValueError("input_mode must be byte_stream or access_unit")
    config = sized(kind)
    config.input_mode = BYTE_STREAM if input_mode == "byte_stream" else ACCESS_UNIT
    config.epoch = unsigned("epoch", epoch, 64)
    return config


def copy_pcm(block) -> array:
    pcm = array("f")
    if block.frames:
        pcm.frombytes(C.string_at(block.pcm, block.frames * block.channels * C.sizeof(C.c_float)))
    return pcm


def buffer_for(data):
    view = memoryview(data).cast("B")
    size = unsigned("byte_count", len(view), 32)
    return (C.c_ubyte * size).from_buffer_copy(view)


_T = TypeVar("_T")


class _PcmReader(Generic[_T]):
    def __init__(self, library, codec: str, feature: str, config, block_type, copy_block):
        self.library, self._handle = library, P()
        self._codec, self._block_type, self._copy = codec, block_type, copy_block
        library.require(feature)
        status = library.call(f"{codec}_create", C.byref(config), C.byref(self._handle))
        if status != OK:
            raise Error(f"{codec}_create", status)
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
            self.library.call(f"{self._codec}_destroy", handle)

    def _live(self):
        if not self._handle:
            raise ClosedError(f"{self._codec} reader is closed")
        return self._handle

    def diagnostic(self) -> dict:
        return _decoder_diagnostic(self.library, f"{self._codec}_diagnostic", self._live())

    def _fail(self, operation, status):
        try:
            diagnostic = self.diagnostic()
            if diagnostic["status"] != status:
                diagnostic = None
        except Error:
            diagnostic = None
        raise Error(operation, status, diagnostic)

    def _push_at(self, buffer, offset):
        consumed, block = U32(), sized(self._block_type)
        status = self.library.call(f"{self._codec}_push", self._live(), C.byref(buffer, offset),
                                   len(buffer) - offset, C.byref(consumed), C.byref(block))
        if status not in (OK, NEED_INPUT):
            self._fail(f"{self._codec}_push", status)
        return consumed.value, self._copy(block) if status == OK else None

    def _pending_block(self):
        # decode() may be suspended with several packets left in the same chunk.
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

    def push(self, data: bytes | bytearray | memoryview) -> tuple[int, _T | None]:
        """Return (bytes consumed, block or None). Resubmit the unconsumed suffix."""
        block = self._pending_block()
        if block is not None:
            return 0, block
        return self._push_at(buffer_for(data), 0)

    def finish(self) -> _T | int:
        """Return one remaining block per call, then ooa.END."""
        pending = self._pending_block()
        if pending is not None:
            return pending
        block = sized(self._block_type)
        status = self.library.call(f"{self._codec}_finish", self._live(), C.byref(block))
        if status == END:
            return END
        if status != OK:
            self._fail(f"{self._codec}_finish", status)
        return self._copy(block)

    def reset(self, *, epoch: int | None = None) -> None:
        """Discard buffered input, lookahead and history. Restart all clocks at zero."""
        if epoch is None:
            epoch = (self.epoch + 1) % (1 << 64)
        status = self.library.call(f"{self._codec}_reset", self._live(), unsigned("epoch", epoch, 64))
        if status != OK:
            self._fail(f"{self._codec}_reset", status)
        self.epoch = epoch
        self._pending = self._iterator = None

    def decode(self, chunks: Iterable[bytes], *, preroll: int = 0) -> Iterator[_T]:
        """Decode through EOF. Keep output AU numbers >= preroll on the original sample clock."""
        self._live()
        preroll = unsigned("preroll", preroll, 64)
        if self._iterator is not None:
            raise RuntimeError(f"a decode iterator is already active on this {self._codec} reader")
        token = self._iterator = object()
        try:
            inputs = iter(chunks)
            while self._iterator is token:
                if self._pending is None:
                    try:
                        chunk = next(inputs)
                    except StopIteration:
                        break
                    self._pending = buffer_for(chunk), 0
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
