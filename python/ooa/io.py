# SPDX-License-Identifier: Apache-2.0
"""Local file probing, PCM cursors and float32 WAVE export through libooa_io."""
from __future__ import annotations

from array import array
from contextlib import contextmanager
import ctypes as C
from dataclasses import dataclass, field, replace
import math
import os
from pathlib import Path
import sys
from threading import Lock
from typing import Callable

from . import (END, I32, OK, OUT_HEADER, P, STATUS_NAMES, U32, U64, ClosedError, Error, Speaker,
               SpeakerStruct, sized, speaker, unsigned)
from .render import AudioBuffer, LAYOUTS


@dataclass(frozen=True)
class StreamInfo:
    index: int
    codec: str | None
    language: str | None
    title: str | None
    sample_rate: int | None
    channels: int | None
    is_default: bool


@dataclass(frozen=True)
class ProgrammeInfo:
    stream: int
    programme: int
    sample_rate: int | None
    dependents: int


@dataclass(frozen=True)
class FileInfo:
    """Audio streams and, for a selection, programmes from its first complete access unit."""
    streams: tuple[StreamInfo, ...]
    programmes: tuple[ProgrammeInfo, ...]


@dataclass(frozen=True)
class IoStats:
    """TrueHD index use, elementary stream bytes and skipped PCM frames."""
    index_reused: bool
    scan_bytes: int
    read_bytes: int
    preroll_frames: int
    checkpoints: int


@dataclass(frozen=True)
class PcmBlock:
    """Audible PCM on the zero-based output timeline, in cursor speaker order."""
    start_sample: int
    planes: tuple[array, ...] = field(repr=False)

    @property
    def sample_count(self) -> int:
        return len(self.planes[0])


@dataclass(frozen=True)
class RenderedFile:
    path: Path
    sample_rate: int
    speakers: tuple[Speaker, ...]
    frame_count: int


class _Error(C.Structure):
    _fields_ = OUT_HEADER + [("offset_known", U32), ("source_byte_offset", U64),
                             ("operation", C.c_char * 64), ("message", C.c_char * 384),
                             ("core_known", U32), ("core_stage", U32), ("detail", I32),
                             ("bit_known", U32), ("source_bit_offset", U64)]


class _Stream(C.Structure):
    _fields_ = [("struct_size", U32), ("index", U32), ("sample_rate", U32), ("channels", U32),
                ("is_default", U32), ("codec", C.c_char_p), ("language", C.c_char_p), ("title", C.c_char_p)]


class _Programme(C.Structure):
    _fields_ = [("struct_size", U32), ("stream", U32), ("programme", U32), ("sample_rate", U32),
                ("dependents", U32)]


_OnStream = C.CFUNCTYPE(I32, P, C.POINTER(_Stream))
_OnProgramme = C.CFUNCTYPE(I32, P, C.POINTER(_Programme))


class _ProbeConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("stream", U32), ("programme_known", U32), ("programme", U32),
                ("user", P), ("on_stream", _OnStream), ("on_programme", _OnProgramme)]


class _Config(C.Structure):
    _fields_ = [("struct_size", U32), ("stream", U32), ("programme", U32), ("layout", U32),
                ("index_path", C.c_char_p)]


class _Info(C.Structure):
    _fields_ = OUT_HEADER + [("stream", U32), ("programme", U32), ("layout", U32), ("sample_rate", U32),
                             ("channels", U32), ("frame_count_known", U32), ("frame_count", U64),
                             ("speakers", SpeakerStruct * 16)]

    def speaker_order(self):
        speakers = tuple(speaker(item) for item in self.speakers[:self.channels])
        if self.layout == LAYOUTS["binaural"][0]:
            return tuple(replace(s, name=name) for s, name in zip(speakers, ("left_ear", "right_ear")))
        return speakers


class _Block(C.Structure):
    _fields_ = OUT_HEADER + [("frames", U32), ("start_sample", U64)]


class _Stats(C.Structure):
    _fields_ = OUT_HEADER + [("index_reused", U32), ("scan_bytes", U64), ("read_bytes", U64),
                             ("preroll_frames", U64), ("checkpoints", U64)]


_Cancel = C.CFUNCTYPE(U32, P)


class _Api(C.Structure):
    _fields_ = [("abi_major", U32), ("abi_minor", U32), ("written_size", U32),
                ("probe", C.CFUNCTYPE(I32, P, C.c_char_p, P, P)),
                ("open", C.CFUNCTYPE(I32, P, C.c_char_p, P, P, P, P)),
                ("read", C.CFUNCTYPE(I32, P, P, P, P)),
                ("seek", C.CFUNCTYPE(I32, P, U64, P, P, P)),
                ("close", C.CFUNCTYPE(None, P)),
                ("render_file", C.CFUNCTYPE(I32, P, C.c_char_p, C.c_char_p, P, U64, U64, P, P)),
                ("stats", C.CFUNCTYPE(I32, P, C.POINTER(_Stats)))]


def _text(value: bytes | None) -> str | None:
    return value.decode(errors="replace") if value else None


def _check(name: str, status: int, error: _Error):
    if status != OK:
        raise Error(name, status, {"status": status, "status_name": STATUS_NAMES.get(status, str(status)),
                                   "stage": _text(error.operation) or name, "message": _text(error.message),
                                   "byte": error.source_byte_offset if error.offset_known else None,
                                   "bit": error.source_bit_offset if error.bit_known else None,
                                   "core_stage": error.core_stage if error.core_known else None,
                                   "detail": error.detail if error.core_known else None})


def _path(value) -> bytes:
    path = os.fspath(value)
    if not isinstance(path, str):
        raise TypeError("expected a text path")
    if "\0" in path:
        raise ValueError("path contains a null character")
    return path.encode("utf-8")


def _optional(name: str, value: int | None, bits: int) -> int:
    sentinel = (1 << bits) - 1
    if value is None:
        return sentinel
    if unsigned(name, value, bits) == sentinel:
        raise ValueError(f"{name} must be less than {sentinel}")
    return value


class _FileIO:
    """Each cursor retains both shared libraries through this binding."""

    def __init__(self, directory: Path, core: C.CDLL):
        names = {"darwin": ("libooa_io.dylib",), "win32": ("ooa_io.dll", "libooa_io.dll")}.get(
            sys.platform, ("libooa_io.so", "libooa_io.so.0"))
        for name in names:
            if (directory / name).is_file():
                self._dll = C.CDLL(str(directory / name))
                break
        else:
            raise FileNotFoundError(f"no libooa_io under {directory}")
        self.core = core
        try:
            entry = self._dll.ooa_io_get_api
        except AttributeError as exc:
            raise Error("ooa_io_get_api", -10) from exc
        entry.argtypes, entry.restype = [U32, U32, U32, P], I32
        self.api = api = _Api()
        status = entry(1, 0, C.sizeof(api), C.byref(api))
        if status != OK:
            raise Error("ooa_io_get_api", status)
        required = _Api._fields_[3:] if api.abi_minor >= 1 else _Api._fields_[3:-1]
        last = getattr(_Api, required[-1][0])
        if (api.abi_major != 1 or api.written_size < last.offset + last.size or
                not all(getattr(api, name) for name, _ in required)):
            raise Error("ooa_io_get_api", -10)
        self.abi = (api.abi_major, api.abi_minor)

    def _require_1_1(self, feature: str) -> None:
        if self.abi < (1, 1):
            raise Error(feature, -10, {"stage": "ooa_io_get_api",
                                       "message": f"{feature} requires libooa_io ABI 1.1"})

    def _config(self, layout, stream, programme, index_path):
        if not isinstance(layout, str):
            raise TypeError("layout must be a string")
        if layout not in LAYOUTS:
            raise ValueError(f"unknown layout {layout!r}")
        config = sized(_Config)
        config.layout = LAYOUTS[layout][0]
        config.stream = _optional("stream", stream, 32)
        if programme is not None:
            config.programme = unsigned("programme", programme, 32)
        if index_path is not None:
            self._require_1_1("index_path")
            config.index_path = _path(index_path)
        elif self.abi == (1, 0):
            config.struct_size = _Config.index_path.offset
        return config

    def probe(self, path, stream, programme) -> FileInfo:
        config, error = sized(_ProbeConfig), sized(_Error)
        config.stream = _optional("stream", stream, 32)
        if programme is not None:
            config.programme_known = 1
            config.programme = unsigned("programme", programme, 32)
        streams, programmes = [], []
        callback_error = None

        def collect(items, convert):
            def append(_user, record):
                nonlocal callback_error
                try:
                    items.append(convert(record.contents))
                    return OK
                except BaseException as exc:
                    callback_error = exc
                    return -3  # Return through C before raising the Python exception.
            return append

        config.on_stream = _OnStream(collect(streams, lambda s: StreamInfo(
            s.index, _text(s.codec), _text(s.language), _text(s.title), s.sample_rate or None,
            s.channels or None, bool(s.is_default))))
        if stream is not None or programme is not None:
            config.on_programme = _OnProgramme(collect(programmes, lambda p: ProgrammeInfo(
                p.stream, p.programme, p.sample_rate or None, p.dependents)))
        status = self.api.probe(self.core.ooa_get_api, _path(path), C.byref(config), C.byref(error))
        if callback_error is not None:
            raise callback_error
        _check("probe", status, error)
        return FileInfo(tuple(streams), tuple(programmes))

    def render_file(self, src, dst, layout, stream, programme, start_sample, frame_count, index_path) -> RenderedFile:
        config = self._config(layout, stream, programme, index_path)
        info, error = sized(_Info), sized(_Error)
        output = _path(dst)
        first = unsigned("start_sample", start_sample, 64)
        count = _optional("frame_count", frame_count, 64)
        status = self.api.render_file(self.core.ooa_get_api, _path(src), output, C.byref(config),
                                      first, count, C.byref(info), C.byref(error))
        _check("render_file", status, error)
        return RenderedFile(Path(output.decode()), info.sample_rate, info.speaker_order(), info.frame_count)


class PcmCursor:
    """One fixed file selection. Use serially on a worker and close after use."""

    def __init__(self, io: _FileIO, path, layout: str, stream: int | None, programme: int | None,
                 index_path: str | os.PathLike | None = None):
        self._io, self._handle, self._lock = io, P(), Lock()
        config = io._config(layout, stream, programme, index_path)
        info, error = sized(_Info), sized(_Error)
        status = io.api.open(io.core.ooa_get_api, _path(path), C.byref(config), C.byref(self._handle),
                             C.byref(info), C.byref(error))
        _check("open", status, error)
        self._info, self._layout, self._speakers = info, layout, info.speaker_order()

    @property
    def stream(self) -> int:
        return self._info.stream

    @property
    def programme(self) -> int:
        return self._info.programme

    @property
    def layout(self) -> str:
        return self._layout

    @property
    def sample_rate(self) -> int:
        return self._info.sample_rate

    @property
    def frame_count(self) -> int | None:
        return self._info.frame_count if self._info.frame_count_known else None

    @property
    def speakers(self) -> tuple[Speaker, ...]:
        return self._speakers

    @property
    def stats(self) -> IoStats:
        """Read a snapshot of the open TrueHD cursor's counters (libooa_io ABI 1.1)."""
        with self._exclusive():
            handle = self._live()
            self._io._require_1_1("stats")
            stats = sized(_Stats)
            status = self._io.api.stats(handle, C.byref(stats))
            if status != OK:
                raise Error("stats", status)
            return IoStats(bool(stats.index_reused), stats.scan_bytes, stats.read_bytes,
                           stats.preroll_frames, stats.checkpoints)

    @property
    def closed(self) -> bool:
        return not self._handle

    @contextmanager
    def _exclusive(self):
        # ctypes releases the GIL, and seek may call back into Python.
        if not self._lock.acquire(blocking=False):
            raise RuntimeError("PCM cursor is already in use")
        try:
            yield
        finally:
            self._lock.release()

    def _live(self):
        if self.closed:
            raise ClosedError("PCM cursor is closed")
        return self._handle

    def __enter__(self):
        self._live()
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def close(self) -> None:
        """Release the cursor once. Delivered PCM and speaker metadata remain valid."""
        with self._exclusive():
            if self._handle:
                handle = self._handle.value
                self._handle.value = None
                self._io.api.close(handle)

    def read(self, n: int) -> PcmBlock | None:
        """Read up to n frames per channel. Only clean, drained EOF returns None."""
        with self._exclusive():
            handle = self._live()
            if not unsigned("n", n, 32):
                raise ValueError("n must be positive")
            # Bound the host buffer to 256 KiB for a 16-channel read.
            capacity = min(n, 4096)
            planes = tuple(array("f", [0]) * capacity for _ in self.speakers)
            buffer = sized(AudioBuffer)
            buffer.channel_count, buffer.frame_capacity = len(planes), capacity
            buffer.planes = (C.POINTER(C.c_float) * len(planes))(
                *((C.c_float * capacity).from_buffer(p) for p in planes))
            block, error = sized(_Block), sized(_Error)
            status = self._io.api.read(handle, C.byref(buffer), C.byref(block), C.byref(error))
            if status == END:
                self._info.frame_count = block.start_sample
                self._info.frame_count_known = 1
                return None
            _check("read", status, error)
            del buffer  # Release the exported views before shortening the arrays.
            if block.frames < capacity:
                for plane in planes:
                    del plane[block.frames:]
            return PcmBlock(block.start_sample, planes)

    def seek(self, *, sample: int | None = None, seconds: float | None = None,
             cancel: Callable[[], bool] | None = None) -> int:
        """Position the next read by sample or seconds (rounded down). A true cancel()
        requests cancellation and preserves the original position and pending PCM."""
        with self._exclusive():
            handle = self._live()
            if (sample is None) == (seconds is None):
                raise ValueError("provide exactly one of sample or seconds")
            if seconds is not None:
                if isinstance(seconds, bool) or not isinstance(seconds, (int, float)):
                    raise TypeError("seconds must be a number")
                frames = seconds * self.sample_rate
                if isinstance(frames, float) and not math.isfinite(frames):
                    raise ValueError("seconds must specify a finite sample position")
                sample = math.floor(frames)
            target = unsigned("sample", sample, 64)
            if cancel is not None and not callable(cancel):
                raise TypeError("cancel must be callable")
            callback_error = None

            def cancelled(_user):
                nonlocal callback_error
                try:
                    return int(bool(cancel()))
                except BaseException as exc:
                    callback_error = exc
                    return 1

            callback = _Cancel(cancelled) if cancel is not None else None
            error = sized(_Error)
            status = self._io.api.seek(handle, target, callback, None, C.byref(error))
            if callback_error is not None:
                raise callback_error
            _check("seek", status, error)
            return target
