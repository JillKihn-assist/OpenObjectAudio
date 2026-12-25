# SPDX-License-Identifier: Apache-2.0
"""Host-fed DASH media segments. Network and manifest handling stay with the caller."""
from __future__ import annotations

import ctypes as C
from dataclasses import dataclass

from . import END, NEED_INPUT, OK, OUT_HEADER, ClosedError, Error, I32, P, U32, U64, sized, unsigned


class _Config(C.Structure):
    _fields_ = [("struct_size", U32), ("window", U32), ("max_attempts", U32), ("max_segment_bytes", U32)]


class _Format(C.Structure):
    _fields_ = OUT_HEADER + [("track_id", U32), ("timescale", U32), ("sample_rate", U32), ("frames_per_au", U32)]


class _Request(C.Structure):
    _fields_ = OUT_HEADER + [("attempt", U32), ("ticket", U64), ("segment", U64)]


class _Unit(C.Structure):
    _fields_ = OUT_HEADER + [("byte_count", U32), ("bytes", P), ("segment", U64), ("segment_offset", U64),
                             ("decode_time", U64), ("stretch", U64), ("duration", U32),
                             ("stretch_start", U32), ("major_sync", U32)]


class _Info(C.Structure):
    _fields_ = OUT_HEADER + [("status", I32), ("disposition", U32), ("attempts_left", U32), ("segment", U64),
                             ("byte_offset", U64), ("duplicate_fragments", U64), ("message", C.c_char_p)]


@dataclass(frozen=True)
class TrackFormat:
    track_id: int
    timescale: int
    sample_rate: int
    frames_per_au: int


@dataclass(frozen=True)
class SegmentRequest:
    ticket: int
    segment: int
    attempt: int


@dataclass(frozen=True)
class AccessUnit:
    data: bytes
    segment: int
    segment_offset: int
    decode_time: int
    duration: int
    stretch: int
    stretch_start: bool
    major_sync: bool


def _bytes(data):
    view = memoryview(data).cast("B")
    count = unsigned("byte_count", len(view), 32)
    return (data if isinstance(data, bytes) else bytes(view)), count


class SegmentFeed:
    """One serial worker. Store the ticket with each outstanding fetch."""
    _handle = None

    def __init__(self, library, init, *, track_id, window, max_attempts, max_segment_bytes):
        library.require("truehd_segments")
        self._lib = library
        cfg = sized(_Config)
        cfg.window = unsigned("window", window, 32)
        cfg.max_attempts = unsigned("max_attempts", max_attempts, 32)
        cfg.max_segment_bytes = unsigned("max_segment_bytes", max_segment_bytes, 32)
        handle = P()
        status = library.call("truehd_feed_create", C.byref(cfg), C.byref(handle))
        if status != OK:
            raise Error("truehd_feed_create", status)
        self._handle = handle
        try:
            self.initialize(init, track_id=track_id)
        except BaseException:
            self.close()
            raise

    def close(self):
        if self._handle:
            self._lib.call("truehd_feed_destroy", self._handle)
            self._handle = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        self.close()

    def _call(self, operation, *args):
        if not self._handle:
            raise ClosedError("TrueHD feed is closed")
        name = "truehd_feed_" + operation
        status = self._lib.call(name, self._handle, *args)
        if status < 0:
            info = self._info()
            raise Error(name, status, dict(stage="truehd_segments", segment=info.segment, byte=info.byte_offset,
                                           attempts_left=info.attempts_left, message=info.message.decode("utf-8")))
        return status

    def _info(self):
        info = sized(_Info)
        self._call("info", C.byref(info))
        return info

    @property
    def duplicate_fragments(self) -> int:
        return self._info().duplicate_fragments

    def initialize(self, init, *, track_id=0) -> TrackFormat:
        """Replace all scheduled input and invalidate old tickets, even on a parse error."""
        target = unsigned("track_id", track_id, 32)
        data, size = _bytes(init)
        out = sized(_Format)
        self.format = None
        self.finished = False
        self._call("initialize", data, size, target, C.byref(out))
        self.format = TrackFormat(out.track_id, out.timescale, out.sample_rate, out.frames_per_au)
        return self.format

    def schedule(self, segment: int, *, discontinuity=False):
        self._call("schedule", unsigned("segment", segment, 64), int(bool(discontinuity)))

    def finish(self):
        """Seal scheduling. Keep fetching and draining until finished."""
        self._call("finish")

    def next_request(self) -> SegmentRequest | None:
        request = sized(_Request)
        if self._call("next_request", C.byref(request)) != OK:
            return None
        return SegmentRequest(request.ticket, request.segment, request.attempt)

    def deliver(self, ticket: int, data, *, final: bool | None = None) -> str:
        """Omit final for a whole segment. Use False then True for an ordered series of chunks."""
        mode = 0 if final is None else (2 if final else 1)
        self._call("deliver", unsigned("ticket", ticket, 64), *_bytes(data), mode)
        return ("accepted", "duplicate", "stale")[self._info().disposition]

    def fail(self, ticket: int) -> int:
        """Report a failed fetch and return the number of remaining attempts."""
        self._call("fail", unsigned("ticket", ticket, 64))
        return self._info().attempts_left

    def cancel(self, ticket: int):
        self._call("cancel", unsigned("ticket", ticket, 64))

    def drop_from(self, segment: int):
        self._call("drop_from", unsigned("segment", segment, 64))
        self.finished = False

    def next_unit(self) -> AccessUnit | None:
        """Copy one complete AU. None means wait for data, or EOF if finished."""
        unit = sized(_Unit)
        status = self._call("next_unit", C.byref(unit))
        if status in (NEED_INPUT, END):
            self.finished = status == END
            return None
        return AccessUnit(C.string_at(unit.bytes, unit.byte_count), unit.segment, unit.segment_offset,
                          unit.decode_time, unit.duration, unit.stretch, bool(unit.stretch_start),
                          bool(unit.major_sync))
