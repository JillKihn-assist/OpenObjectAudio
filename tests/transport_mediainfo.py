# SPDX-License-Identifier: Apache-2.0
"""Independent DTS-UHD framing from individual X88 audio chunks."""
import ctypes as C
from fractions import Fraction
from hashlib import sha256
import os
import xml.etree.ElementTree as ET


class MediaInfoReader:
    def __init__(self, path):
        library = (C.WinDLL if os.name == 'nt' else C.CDLL)(str(path.resolve()))

        def bind(name, result, *args):
            fn = getattr(library, 'MediaInfoA_' + name)
            fn.restype, fn.argtypes = result, args
            return fn

        handle, data, size = C.c_void_p, C.c_char_p, C.c_size_t
        self.new = bind('New', handle)
        self.delete = bind('Delete', None, handle)
        self.option = bind('Option', data, handle, data, data)
        self.start = bind('Open_Buffer_Init', size, handle, C.c_uint64, C.c_uint64)
        self.feed = bind('Open_Buffer_Continue', size, handle, data, size)
        self.finish = bind('Open_Buffer_Finalize', size, handle)
        self.report = bind('Inform', data, handle, size)

    def frames(self, bursts, lookahead):
        handle = self.new()
        try:
            self.option(handle, b'ParseSpeed', b'1')
            self.option(handle, b'Details', b'1')
            self.option(handle, b'Inform', b'XML')
            self.start(handle, -1, 0)  # Unknown length, no container or sample table.
            for _, chunk in bursts:
                self.feed(handle, chunk, len(chunk))
            # FrameSynchPoint_Test needs the next sync word before emitting the final AU.
            self.feed(handle, lookahead, len(lookahead))
            self.finish(handle)
            trace = ET.fromstring(self.report(handle, 0))
        finally:
            self.delete(handle)
        frames = trace.findall('./{*}media/{*}block[@name="Frame"]')
        if not frames or trace.find('./{*}creatingLibrary').get('version') != '26.12':
            raise ValueError('expected a DTS-UHD frame trace from MediaInfoLib 26.12')
        return frames


def check_smoothing(frames, packets):
    # TS 103 491 Tables 6-11 and 6-26. MediaTrace reports the coded FTOC and
    # smoothed payload lengths before adding one, and actual audio chunk sizes.
    payload = './{*}block[@name="ExtractPBRSmoothParams"]/{*}data[@name="AudioChunksCumulSmoothPayload"]'
    if frames[0].find(payload) is None:
        return False
    sizes = {}
    offset = 0
    for packet in packets:
        sizes[offset] = int(packet['size'])
        offset += sizes[offset]
    for frame in frames:
        start = int(frame.get('offset'))
        header = 1 + int(frame.find('./{*}block[@name="FTOCPayloadinBytes"]').get('info'))
        chunks = frame.find('./{*}block[@name="ExtractChunkNaviData"]')
        header += sum(int(b.get('info')) for b in chunks.findall('./{*}block[@name="MDChunkSize"]'))
        logical = sum(int(b.get('info')) for b in chunks.findall('./{*}block[@name="AudioChunkSize"]'))
        # Section 6.4.16.7 aligns the physical payload start to the next DWORD.
        physical = ((header + 3) & ~3) + 1 + int(frame.findtext(payload))
        if int(frame.get('size')) != header + logical or sizes.get(start) != physical:
            raise AssertionError(f'unexpected MediaInfo PBR extent or MP4 packet length at {start}')
    return True


def check_frames(frames, bursts, byte_rate, end_pa, timeline, rate, origin=0):
    base, packets = timeline
    if len(frames) != len(packets):
        raise AssertionError(f'MediaInfo reported {len(frames)} of {len(packets)} AUs')
    # Map the parser's compressed-byte boundaries back to the actual carrier.
    # Neither the burst count nor MBControl is used to select fragments.
    positions = {}
    offset = 0
    for i, (pa, chunk) in enumerate(bursts):
        positions[offset] = (i, pa)
        offset += len(chunk)
    positions[offset] = (len(bursts), end_pa)
    duration = None
    for frame, packet in zip(frames, packets):
        start, size = int(frame.get('offset')), int(frame.get('size'))
        first, pa = positions[start]
        stop, end = positions[start + size]
        digest = sha256()
        for _, chunk in bursts[first:stop]:
            digest.update(chunk)
        sync = int(frame.findtext('./{*}data[@name="SyncWord"]'))
        if sync == 0x40411bf2:
            fields = {d.get('name'): int(d.get('info2').split()[0])
                      for d in frame.findall('./{*}block[@name="ExtractStreamParams"]/{*}data')
                      if d.get('name') in ('FrameDurationCode', 'ClockRateInHz', 'SampleRateMod')}
            duration = Fraction(fields['FrameDurationCode'], fields['ClockRateInHz'])
            if fields['SampleRateMod'] != rate:
                raise AssertionError(f'MediaInfo sample rate differs at {start}')
        actual = (sync, size, 'SHA256:' + digest.hexdigest(),
                  Fraction(pa - origin, byte_rate), Fraction(end - pa, byte_rate), duration)
        expected = (0x40411bf2 if 'K' in packet['flags'] else 0x71c442e8,
                    int(packet['size']), packet['data_hash'], base * packet['pts'],
                    base * packet['duration'], base * packet['duration'])
        if actual != expected:
            raise AssertionError(f'MediaInfo AU differs at {start}: {actual} != {expected}')
