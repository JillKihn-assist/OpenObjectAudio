# SPDX-License-Identifier: Apache-2.0
"""ADM/BW64 reading through libooa's C reader (ABI 1.4).

AdmReader reads a seekable source: a path, a bytes-like object or a binary
file with seek() and read(). Metadata and frames are copied into Python
objects, so they stay valid after the reader closes. The reader keeps its
source until close(); a file object passed in stays open and owned by the
caller.
"""
from __future__ import annotations

import ctypes as C
from dataclasses import dataclass, field
import os
from pathlib import Path
from typing import Iterator, Optional, Tuple

from . import (I32, OK, OUT_HEADER, P, U32, U64, ClosedError, Error, STATUS_NAMES, sized, unsigned)
from .scene import NativeFrame, SceneFrame, copy_frame

END, IO_ERROR = 3, -13
STAGES = ["container", "xml", "binding", "timeline", "reader"]
READ_AT = C.CFUNCTYPE(I32, P, U64, P, U64)


class Input(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("context", P), ("read_at", READ_AT),
                ("byte_count", U64)]


class Config(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("programme_id", C.c_char_p), ("epoch", U64),
                ("limits", P), ("complementary_objects", C.POINTER(C.c_char_p)),
                ("complementary_object_count", U32), ("complementary_reserved", U32)]


class DiagnosticStruct(C.Structure):
    _fields_ = OUT_HEADER + [
        ("status", I32), ("stage", U32), ("byte_known", U32), ("xml_line_known", U32), ("xml_column_known", U32),
        ("chna_row_known", U32), ("byte_offset", U64), ("xml_line", U64), ("xml_column", U64), ("chna_row", U32),
        ("message_bytes", U64), ("message", C.c_char * 256)]


class MetadataView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("sample_rate", U32), ("channels", U32), ("bits_per_sample", U32), ("declared_programme_frames_known", U32),
        ("explicit_version_known", U32), ("explicit_version", U32), ("source_frames", U64),
        ("readable_frames", U64), ("declared_programme_frames", U64), ("programme_count", U64),
        ("element_count", U64), ("profile", C.c_char_p), ("selected_programme", C.c_char_p), ("axml", P),
        ("axml_bytes", U64), ("sample_format", U32), ("valid_bits_per_sample", U32), ("diffuse", U32),
        ("diffuse_reserved", U32), ("complementary_group_count", U64)]


class ProgrammeView(C.Structure):
    _fields_ = OUT_HEADER + [("id", C.c_char_p), ("name", C.c_char_p), ("start", C.c_char_p), ("end", C.c_char_p)]


class BindingView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("element_id", U64), ("signal_id", U64), ("content_id", C.c_char_p), ("channel_id", C.c_char_p),
        ("uid", C.c_char_p), ("content_occurrence", U64), ("object_path_count", U64), ("pack_path_count", U64),
        ("pack_instance", U64), ("slot", U64), ("physical_track_known", U32), ("physical_track", U32),
        ("chna_row_known", U32), ("chna_row", U32)]


class PathView(C.Structure):
    _fields_ = OUT_HEADER + [("id", C.c_char_p), ("occurrence", U64), ("alternative_value_set", C.c_char_p)]


class GroupView(C.Structure):
    _fields_ = OUT_HEADER + [("members", C.POINTER(C.c_char_p)), ("member_count", U64), ("selected", C.c_char_p)]


OBJECT_PATH, PACK_PATH = 0, 1


def _text(value: Optional[bytes]) -> Optional[str]:
    return value.decode("utf-8", errors="replace") if value is not None else None


@dataclass(frozen=True)
class AdmProgramme:
    id: str
    name: str
    start: Optional[str]  # As authored.
    end: Optional[str]


@dataclass(frozen=True)
class AdmBinding:
    """The source identity of one element: its TrackUID, CHNA row and physical track."""
    element_id: int
    signal_id: int
    content_id: Optional[str]
    content_occurrence: int
    channel_id: Optional[str]
    track_uid: Optional[str]  # None for a silent slot.
    object_path: Tuple[Tuple[str, int], ...]  # (audioObjectID, occurrence of that reference).
    pack_path: Tuple[str, ...]
    pack_instance: int
    slot: int
    physical_track: Optional[int]  # One-based, as CHNA numbers tracks.
    chna_row: Optional[int]  # Zero-based.
    # Per object_path entry: the alternativeValueSet active on this path, or None.
    alternative_value_sets: Tuple[Optional[str], ...] = ()


@dataclass(frozen=True)
class AdmComplementaryGroup:
    """Mutually exclusive objects the presentation reaches: the default first."""
    members: Tuple[str, ...]
    selected: str


@dataclass(frozen=True)
class AdmMetadata:
    profile: str
    sample_rate: int
    channels: int
    bits_per_sample: int
    adm_version: Optional[int]  # The declared BS.2076 version, when the AXML gives one.
    source_frames: int
    declared_programme_frames: Optional[int]  # From the programme's start and end.
    readable_frames: int
    programmes: Tuple[AdmProgramme, ...]
    selected_programme: Optional[str]  # None when the reader presents the root objects.
    bindings: Tuple[AdmBinding, ...]
    axml: bytes = field(repr=False)
    sample_format: str = "integer"  # "integer" PCM or IEEE "float"; bits_per_sample is the container word.
    valid_bits_per_sample: int = 0  # Bits carrying signal.
    diffuse: bool = False  # A selected Objects block is diffuse: render with decorrelate=True.
    complementary_groups: Tuple[AdmComplementaryGroup, ...] = ()


def _diagnostic(d: DiagnosticStruct) -> dict:
    known = lambda flag, value: value if flag else None  # noqa: E731
    return {"status": d.status, "status_name": STATUS_NAMES.get(d.status, str(d.status)),
            "stage": STAGES[d.stage] if d.stage < len(STAGES) else str(d.stage),
            "byte": known(d.byte_known, d.byte_offset), "xml_line": known(d.xml_line_known, d.xml_line),
            "xml_column": known(d.xml_column_known, d.xml_column), "chna_row": known(d.chna_row_known, d.chna_row),
            "message": d.message.decode("utf-8", errors="replace")}


class _Source:
    """The reader's bytes: a file the reader opened, a caller's file, or a buffer."""

    def __init__(self, source):
        self.owned = None
        self.buffer = None
        self.error: Optional[BaseException] = None
        if isinstance(source, (str, os.PathLike)):
            self.file = self.owned = open(Path(source), "rb")
        elif isinstance(source, (bytes, bytearray, memoryview)):
            view = memoryview(source).cast("B")
            self.buffer = (C.c_char * len(view)).from_buffer_copy(view) if len(view) else None
            self.size = len(view)
            return
        elif hasattr(source, "seek") and hasattr(source, "read"):
            self.file = source
        else:
            raise TypeError("source must be a path, a bytes-like object or a seekable binary file")
        try:
            self.size = self.file.seek(0, os.SEEK_END)
        except Exception:
            self.close()
            raise

    def read_at(self, _context, offset: int, destination: int, size: int) -> int:
        try:
            if offset > self.size or size > self.size - offset:
                return IO_ERROR
            if self.buffer is not None:
                C.memmove(destination, C.addressof(self.buffer) + offset, size)
                return OK
            self.file.seek(offset)
            data = self.file.read(size)
            if data is None or len(data) != size:
                return IO_ERROR
            C.memmove(destination, data, size)
            return OK
        except BaseException as error:  # A callback must not unwind through libooa.
            self.error = error
            return IO_ERROR

    def close(self) -> None:
        if self.owned is not None:
            owned, self.owned = self.owned, None
            owned.close()


class AdmReader:
    """One ADM programme read through the C reader. Use as a context manager or call close().

    read() returns the next SceneFrame or None at the end of the readable
    programme; seek() moves to a sample and starts a new epoch. metadata holds
    the programmes, lengths, TrackUIDs, CHNA rows and object paths.
    """

    def __init__(self, library, source, *, programme: Optional[str] = None, epoch: int = 0,
                 complementary_objects: Tuple[str, ...] = ()):
        library.require("adm_read")
        self.library = library
        self.epoch = unsigned("epoch", epoch, 64)
        if programme is not None and not isinstance(programme, str):
            raise TypeError("programme must be an audioProgrammeID string")
        if isinstance(complementary_objects, str) or not all(isinstance(o, str) for o in complementary_objects):
            raise TypeError("complementary_objects must be audioObjectID strings")
        if complementary_objects:
            library._entry("adm_complementary_group")
        self._handle = P()
        self._source = _Source(source)
        self._callback = READ_AT(self._source.read_at)  # Kept alive for the reader's lifetime.
        given = sized(Input)
        given.read_at = self._callback
        given.byte_count = self._source.size
        config = sized(Config)
        config.programme_id = programme.encode("utf-8") if programme is not None else None
        config.epoch = self.epoch
        chosen = (C.c_char_p * max(len(complementary_objects), 1))(*[o.encode("utf-8") for o in complementary_objects])
        config.complementary_objects = C.cast(chosen, C.POINTER(C.c_char_p))
        config.complementary_object_count = len(complementary_objects)
        diagnostic = sized(DiagnosticStruct)
        status = library.call("adm_reader_open", C.addressof(given), C.addressof(config), C.byref(self._handle),
                              C.addressof(diagnostic))
        if status != OK:
            self._source.close()
            raise Error("adm_reader_open", status, _diagnostic(diagnostic)) from self._source.error
        self.metadata = self._metadata()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def __iter__(self) -> Iterator[SceneFrame]:
        while True:
            frame = self.read()
            if frame is None:
                return
            yield frame

    @property
    def closed(self) -> bool:
        return not self._handle

    def close(self) -> None:
        """Destroys the reader and releases its source. Frames and metadata stay valid."""
        if self._handle:
            handle, self._handle = self._handle, P()
            self.library.call("adm_reader_destroy", handle)
        if getattr(self, "_source", None) is not None:
            self._source.close()

    def _live(self):
        if not self._handle:
            raise ClosedError("ADM reader is closed")
        return self._handle

    def _fail(self, operation: str, status: int, diagnostic: DiagnosticStruct):
        error = self._source.error
        self._source.error = None
        raise Error(operation, status, _diagnostic(diagnostic)) from error

    def read(self, max_frames: int = 4096) -> Optional[SceneFrame]:
        """The next frame, at most max_frames long, or None at the end of the programme."""
        max_frames = unsigned("max_frames", max_frames, 32)
        out, diagnostic = P(), sized(DiagnosticStruct)
        status = self.library.call("adm_reader_read", self._live(), max_frames, C.byref(out),
                                   C.addressof(diagnostic))
        if status == END:
            return None
        if status != OK:
            self._fail("adm_reader_read", status, diagnostic)
        try:
            return copy_frame(self.library, out)
        finally:
            self.library.call("frame_release", out)

    def read_native(self, max_frames: int = 4096) -> Optional[NativeFrame]:
        """As read(), but hands out the native frame reference for a renderer;
        the caller releases it."""
        max_frames = unsigned("max_frames", max_frames, 32)
        out, diagnostic = P(), sized(DiagnosticStruct)
        status = self.library.call("adm_reader_read", self._live(), max_frames, C.byref(out),
                                   C.addressof(diagnostic))
        if status == END:
            return None
        if status != OK:
            self._fail("adm_reader_read", status, diagnostic)
        return NativeFrame(self.library, out)

    def seek(self, sample: int, epoch: Optional[int] = None) -> None:
        """Moves to a programme sample (the end is allowed) under a new epoch, by default
        the next one. A failed seek keeps the position and epoch."""
        sample = unsigned("sample", sample, 64)
        epoch = (self.epoch + 1) % (1 << 64) if epoch is None else unsigned("epoch", epoch, 64)
        diagnostic = sized(DiagnosticStruct)
        status = self.library.call("adm_reader_seek", self._live(), sample, epoch, C.addressof(diagnostic))
        if status != OK:
            self._fail("adm_reader_seek", status, diagnostic)
        self.epoch = epoch

    @property
    def position(self) -> int:
        """The next sample read() delivers."""
        value = U64()
        status = self.library.call("adm_reader_position", self._live(), C.byref(value))
        if status != OK:
            raise Error("adm_reader_position", status)
        return value.value

    def _metadata(self) -> AdmMetadata:
        lib, handle = self.library, P()
        status = lib.call("adm_reader_metadata", self._live(), C.byref(handle))
        if status != OK:
            raise Error("adm_reader_metadata", status)
        try:
            return _copy_metadata(lib, handle)
        finally:
            lib.call("adm_metadata_release", handle)


def _copy_metadata(lib, handle) -> AdmMetadata:
    def check(operation, status):
        if status != OK:
            raise Error(operation, status)

    v = sized(MetadataView)
    check("adm_metadata_info", lib.call("adm_metadata_info", handle, C.addressof(v)))
    programmes = []
    for i in range(v.programme_count):
        p = sized(ProgrammeView)
        check("adm_programme", lib.call("adm_programme", handle, i, C.addressof(p)))
        programmes.append(AdmProgramme(_text(p.id), _text(p.name), _text(p.start), _text(p.end)))
    bindings = []
    for i in range(v.element_count):
        b = sized(BindingView)
        check("adm_binding", lib.call("adm_binding", handle, i, C.addressof(b)))
        objects, packs, alternatives = [], [], []
        for j in range(b.object_path_count):
            path = sized(PathView)
            check("adm_binding_path", lib.call("adm_binding_path", handle, i, OBJECT_PATH, j, C.addressof(path)))
            objects.append((_text(path.id), path.occurrence))
            alternatives.append(_text(path.alternative_value_set))
        for j in range(b.pack_path_count):
            path = sized(PathView)
            check("adm_binding_path", lib.call("adm_binding_path", handle, i, PACK_PATH, j, C.addressof(path)))
            packs.append(_text(path.id))
        bindings.append(AdmBinding(b.element_id, b.signal_id, _text(b.content_id), b.content_occurrence,
                                   _text(b.channel_id), _text(b.uid), tuple(objects), tuple(packs), b.pack_instance,
                                   b.slot, b.physical_track if b.physical_track_known else None,
                                   b.chna_row if b.chna_row_known else None, tuple(alternatives)))
    groups = []
    for i in range(v.complementary_group_count):
        g = sized(GroupView)
        check("adm_complementary_group", lib.call("adm_complementary_group", handle, i, C.addressof(g)))
        groups.append(AdmComplementaryGroup(tuple(_text(g.members[n]) for n in range(g.member_count)),
                                            _text(g.selected)))
    axml = C.string_at(v.axml, v.axml_bytes) if v.axml and v.axml_bytes else b""
    return AdmMetadata(_text(v.profile), v.sample_rate, v.channels, v.bits_per_sample,
                       v.explicit_version if v.explicit_version_known else None, v.source_frames,
                       v.declared_programme_frames if v.declared_programme_frames_known else None,
                       v.readable_frames, tuple(programmes), _text(v.selected_programme), tuple(bindings), axml,
                       "float" if v.sample_format == 1 else "integer", v.valid_bits_per_sample or v.bits_per_sample,
                       bool(v.diffuse), tuple(groups))
