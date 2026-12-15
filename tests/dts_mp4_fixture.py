# SPDX-License-Identifier: Apache-2.0
"""Sample tables and fragments for DTS-UHD channel and object fixtures."""
from dataclasses import dataclass
from pathlib import Path
from struct import pack
from typing import Optional


SYNC = bytes.fromhex("40411bf2")
PREDICTIVE = bytes.fromhex("71c442e8")


@dataclass(frozen=True)
class Track:
    samples: tuple[bytes, ...]
    ticks: int                 # Media clock ticks per sample.
    rate: int                  # Decoded PCM frames per second.
    udts: Optional[bytes]      # Box payload, None for the unrelated PCM track.
    clock: int = 48000
    edits: tuple[tuple[int, int], ...] = ()
    edit_version: int = 0
    fourcc: bytes = b"dtsy"
    waveforms: int = 2


def track(path, *, repeat=1, clock=None, edits=(), edit_version=0, presentations=1,
          waveforms=2, representation=6, channel_mask=0):
    """Edits are (media start ticks, movie duration ticks) at unit speed."""
    raw = Path(path).read_bytes()
    # These synthetic ramps have no embedded syncwords. Both FTOCs and
    # XLL payloads are DWORD aligned by the authoring code.
    starts = [i for i in range(0, len(raw), 4) if raw[i:i+4] in (SYNC, PREDICTIVE)]
    samples = tuple(raw[a:b] for a, b in zip(starts, starts[1:] + [len(raw)]))
    # Short sync FTOC, duration unit 512, no time code.
    base = {1: 44100, 2: 48000}[(raw[6] >> 3) & 3]
    if clock is None:
        clock = base
    units = (raw[6] >> 5) + 1
    shift = raw[6] & 3
    duration_code = (1, 2, 4, 8).index(units)
    # Table B-4. PBR can put several logical frames in a physical AU.
    # Reserve at least twice the nominal PCM size and fit every packet.
    payload_code = max((waveforms - 1).bit_length() + duration_code + shift,
                       (max(map(len, samples)) - 1).bit_length() - 11)
    flags = (base == 48000) << 7 | shift << 5 | representation << 2
    udts = pack(">BBIB", 4 | duration_code, payload_code << 5 | (presentations - 1), channel_mask, flags)
    # Last StreamIndex bit, ExpansionBoxPresent, one IDTagPresent per AP.
    udts += bytes((2 + presentations + 7) // 8)
    return Track(samples * repeat, units * 512 * clock // base, base << shift,
                 udts, clock, tuple(edits), edit_version, waveforms=waveforms)


def pcm_track():
    return Track((pack("<hh", 123, -123), pack("<hh", -321, 321)), 1, 48000, None)


def _words(*values):
    return pack(f">{len(values)}I", *values)


def _box(kind, body):
    return pack(">I4s", len(body) + 8, kind) + body


def _full(kind, body, *, version=0, flags=0):
    return _box(kind, _words(version << 24 | flags) + body)


def _tables(t, offsets, co64, sync):
    # AudioSampleEntry signals the base clock even at 2x and 4x PCM rates.
    base = 48000 if t.udts is None or t.udts[6] & 0x80 else 44100
    entry = pack(">6xH8xHH4xI", 1, t.waveforms, 16, base << 16)
    description = (_box(b"sowt", entry) if t.udts is None
                   else _box(t.fourcc, entry + _box(b"udts", t.udts)))
    tables = _full(b"stsd", _words(1) + description)
    n = len(offsets)  # Empty tables for the fragmented initialization segment.
    tables += _full(b"stts", _words(1, n, t.ticks) if n else _words(0))
    tables += _full(b"stsc", _words(1, 1, 1, 1) if n else _words(0))
    tables += _full(b"stsz", _words(0, n, *map(len, t.samples[:n])))
    positions = pack(f">{n}Q", *offsets) if co64 else _words(*offsets)
    tables += _full(b"co64" if co64 else b"stco", _words(n) + positions)
    if sync and t.udts is not None:
        keys = [i for i, au in enumerate(t.samples[:n], 1) if au.startswith(SYNC)]
        tables += _full(b"stss", _words(len(keys), *keys))
    return _box(b"stbl", tables)


def _movie(tracks, offsets, clock, fragmented, co64, sync):
    matrix = _words(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    handler = _full(b"hdlr", _words(0) + b"soun" + bytes(12) + b"audio\0")
    dref = _full(b"dref", _words(1) + _full(b"url ", b"", flags=1))
    media_info = _full(b"smhd", _words(0)) + _box(b"dinf", dref)
    duration = 0
    movie = extensions = b""
    for i, t in enumerate(tracks, 1):
        media_ticks = len(t.samples) * t.ticks
        extent = round(media_ticks * clock / t.clock)
        edits = b""
        if t.edits:
            extent = sum(length for _, length in t.edits)
            fmt = ">QqI" if t.edit_version else ">IiI"
            rows = b"".join(pack(fmt, length, start, 65536) for start, length in t.edits)
            edits = _box(b"edts", _full(b"elst", _words(len(t.edits)) + rows, version=t.edit_version))
        duration = max(duration, extent)
        tkhd = _full(b"tkhd", _words(0, 0, i, 0, extent) + bytes(12) + _words(1 << 24)
                     + matrix + bytes(8), flags=7)
        mdhd = _full(b"mdhd", _words(0, 0, t.clock, media_ticks, 0x55c40000))  # und
        minf = _box(b"minf", media_info + _tables(t, offsets[i-1], co64, sync))
        movie += _box(b"trak", tkhd + edits + _box(b"mdia", mdhd + handler + minf))
        if fragmented:
            default_flags = 0x10000 if sync == "first" and t.udts is not None else 0
            extensions += _full(b"trex", _words(i, 1, t.ticks, 0, default_flags))
    mvhd = _full(b"mvhd", _words(0, 0, clock, duration, 65536, 1 << 24) + bytes(8)
                 + matrix + bytes(24) + _words(len(tracks) + 1))
    return _box(b"moov", mvhd + movie + (_box(b"mvex", extensions) if fragmented else b""))


def _fragment(tracks, positions, first, sequence, sync, separate_runs, base):
    moof = _full(b"mfhd", _words(sequence))
    for i, (t, offsets) in enumerate(zip(tracks, positions), 1):
        if not offsets:
            continue
        traf = _full(b"tfhd", _words(i), flags=0x20000)  # default-base-is-moof
        traf += _full(b"tfdt", pack(">Q", first * t.ticks), version=1)
        stride = 1 if separate_runs else len(offsets)
        for k in range(0, len(offsets), stride):
            run = _words(stride, base + offsets[k])
            samples = t.samples[first+k:first+k+stride]
            flags = 0x201  # data offset, sample sizes
            if t.udts is not None and sync is True:
                flags |= 0x400
            elif sync == "first" and samples[0].startswith(SYNC):
                flags |= 4
                run += _words(0)  # Override the non-sync trex default.
            for au in samples:
                run += _words(len(au))
                if flags & 0x400:
                    run += _words(0x02000000 if au.startswith(SYNC) else 0x01010000)
            traf += _full(b"trun", run, flags=flags)
        moof += _box(b"traf", traf)
    return _box(b"moof", moof)


def mp4(*tracks, movie_clock=90000, co64=False, fragmented=False, fragment_size=None,
        sync=True, separate_mdats=False):
    """Return a bytearray and absolute offsets indexed by stream, then sample.

    Set fragment_size in AUs, starting each fragment on a sync AU (B.3.2).
    sync=False uses implicit all-sync signalling. For fragments with only
    one sync AU per run, sync="first" overrides a predictive trex default.
    """
    data = bytearray(_box(b"ftyp", b"iso6" + _words(0) + b"iso6iso5"))
    offsets = [[] for _ in tracks]
    if fragmented:
        data += _movie(tracks, offsets, movie_clock, True, co64, sync)
    count = max(len(t.samples) for t in tracks)
    step = (fragment_size or count) if fragmented else count
    header = 0 if separate_mdats else 8
    for sequence, first in enumerate(range(0, count, step), 1):
        positions = [[] for _ in tracks]
        payload = bytearray()
        for n in range(first, min(count, first + step)):
            for t, pos in zip(tracks, positions):
                if n < len(t.samples):
                    if separate_mdats:
                        payload += _words(len(t.samples[n]) + 8) + b"mdat"
                    pos.append(len(payload))
                    payload += t.samples[n]
        if fragmented:
            # Offsets in each contiguous run are relative to the moof.
            args = tracks, positions, first, sequence, sync, separate_mdats or len(tracks) > 1
            data += _fragment(*args, len(_fragment(*args, 0)) + header)
        for out, pos in zip(offsets, positions):
            out.extend(len(data) + header + p for p in pos)
        data += payload if separate_mdats else _box(b"mdat", payload)
    if not fragmented:
        data += _movie(tracks, offsets, movie_clock, False, co64, sync)
    return data, offsets
