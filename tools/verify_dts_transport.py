#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline Type IV checks with FFprobe, AndroidX Media3 and Kodi. See docs/TRANSPORT_API.md."""
import argparse
from array import array
from collections import Counter
from fractions import Fraction
from hashlib import sha256
import itertools
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from dts_ace import frame, spectral
from dts_ace_mp4 import track as ace_track
from dts_express_container import express, movie
from dts_mp4_fixture import mp4, pcm_track, track
from dts_standalone_xll_cli import standalone


ADAPTERS = Path(__file__).resolve().parent / 'dts_transport'
# Kodi 21.3-Omega, GPL-2.0-or-later. AndroidX Media3 1.11.1 and Guava, Apache-2.0.
PINS = {
    'kodi/AEBitstreamPacker.h': 'edffe2f4058801e00ad0d50c6dd65ce2b76a2b6c6faa81d9396c0a7b12ba73ef',
    'kodi/AEBitstreamPacker.cpp': '25b89dccbc874b0cec3e7e11724d89b5b08864bb441a4a2e0fb851760b7b4344',
    'kodi/AEPackIEC61937.h': 'f51f9745b6798be171144390200c6558314b06e8f3cebcb5ee830ae74cccdb5a',
    'kodi/AEPackIEC61937.cpp': '5f3732e6a2cbc2aea9829556f35cd9618e4f744180e48fd364b18c23a3e27de0',
    'kodi/AEStreamInfo.h': '2dd874ba814c83e9da013011c4eebfaf79754a1494b7e46d332a519b99e18cb7',
    'media3/media3-common.jar': '6ccfbd7e31867c81b4c213332000ebc8111daaee2ff780ca7c3b6c1d1e6c9f4d',
    'media3/media3-extractor.jar': 'dd8a3ed92d0c013316b1a0a05e236a5f988f61c07c621cd7c283163df3931b89',
    'media3/guava-33.3.1-jre.jar': '4bf0e2c5af8e4525c96e8fde17a4f7307f97f8478f11c4c8e35a0e3298ae4e90',
}


def references(args, root):
    for name, digest in PINS.items():
        data = (args.refs / name).read_bytes()
        if sha256(data).hexdigest() != digest:
            raise ValueError(f'{name}: expected SHA-256 {digest}')
        (root / Path(name).name).write_bytes(data)

    # Only the packer is linked. Channel routing and logging are outside its DTS-HD path.
    (root / 'utils').mkdir()
    (root / 'libavutil').mkdir()
    (root / 'utils/log.h').write_text(
        '#include <cstdlib>\n#define LOGERROR 0\n'
        'struct CLog { static void Log(int, const char*) { std::abort(); } };\n')
    (root / 'libavutil/crc.h').write_text('typedef uint32_t AVCRC;\n')
    (root / 'AEChannelInfo.h').write_text(
        '#pragma once\n#include <cstddef>\n#include <cstdlib>\n'
        'enum AEChannel { AE_CH_RAW };\nstruct CAEChannelInfo {\n'
        '    void operator+=(AEChannel) { std::abort(); }\n'
        '    int Count() const { std::abort(); }\n};\n')
    kodi = root / 'kodi'
    subprocess.run([args.cxx, '-std=c++20', '-I', root, ADAPTERS / 'kodi.cpp',
                    root / 'AEBitstreamPacker.cpp', root / 'AEPackIEC61937.cpp', '-o', kodi], check=True)
    cp = os.pathsep.join(map(str, [root, *root.glob('*.jar'), args.android_jar]))
    subprocess.run(['javac', '-cp', cp, '-d', root, ADAPTERS / 'Media3Probe.java'], check=True)
    return kodi, ['java', '-Djava.awt.headless=true', '-cp', cp, 'Media3Probe']


def packets(ffprobe, path):
    # Demux only. Use integer timestamps, including when the MP4 clock differs from the codec.
    raw = subprocess.check_output([
        ffprobe, '-v', 'error', '-nofind_stream_info', '-select_streams', '1',
        '-show_entries', 'packet=pts,duration,size,data_hash:stream=time_base', '-show_data_hash', 'sha256',
        '-of', 'json', path])
    data = json.loads(raw)
    stream, = data['streams']
    return Fraction(stream['time_base']), data['packets']


def burst(wire, offset, profile):
    # IEC 61937-5:2006/AMD1:2019 Table 6. Pc signals a count of two-word IEC 60958 frames.
    pa, pb, pc, pd = struct.unpack_from('<4H', wire, offset)
    code = (pc >> 8) & 7
    if (pa, pb, pc & ~0x700) != (0xf872, 0x4e1f, 0x11 | profile << 11) or code >= 6:
        raise AssertionError(f'bad Type IV preamble at {offset}')
    end = offset + 4 * (512, 1024, 2048, 4096, 8192, 16384)[code]
    if end > len(wire) or pd < 2 or pd > end - offset - 16:
        raise AssertionError(f'bad period or byte length at {offset}')
    words = array('H', wire[offset + 8:end])
    words.byteswap()
    payload = words.tobytes()
    if any(payload[pd:]):
        raise AssertionError(f'nonzero stuffing at {offset}')
    return end, payload[:pd]


def receive(wire, rate, lanes, count, delay, time_base, records):
    # ExSS uses profile 0. OOA's experimental raw FTOC mapping uses profile 1, even at count=1.
    offset = 0
    byte_rate = rate * lanes * 2
    for packet in records:
        duration = time_base * packet['duration']
        if time_base * packet['pts'] != Fraction(offset, byte_rate):
            raise AssertionError(f'packet PTS differs at {offset}')
        au = bytearray()
        for i in range(count):
            end, payload = burst(wire, offset, 1 if delay else 0)
            if Fraction(end - offset, byte_rate) * count != duration:
                raise AssertionError(f'packet duration differs at {offset}')
            if delay:
                # Table 7. Recover the sequence in wire order without using the sender's split sizes.
                control = payload[0]
                fields = (control >> 7, (1, 2, 4, 8)[(control >> 5) & 3],
                          (control >> 2) & 7, (8, 4, 2, 1)[control & 3])
                if fields != (0, count, i, delay):
                    raise AssertionError(f'bad MBControl at {offset}: {fields}')
                au.extend(payload[1:])
            else:
                prefix, size = struct.unpack_from('>10sH', payload)
                if (prefix != bytes.fromhex('0100000000000000fefe') or (len(payload) + 8) % 16
                        or not 0 <= len(payload) - 12 - size < 16 or any(payload[12 + size:])):
                    raise AssertionError(f'bad DTS-HD wrapper at {offset}')
                au.extend(payload[12:12 + size])
            offset = end
        if len(au) != int(packet['size']) or 'SHA256:' + sha256(au).hexdigest() != packet['data_hash']:
            raise AssertionError(f'payload differs from FFprobe packet at PTS {packet["pts"]}')
        yield au
    if offset != len(wire):
        raise AssertionError(f'trailing bytes after {offset}')


def cases(root):
    # Vary the AU length so a sequence includes odd byte counts and uneven divisions.
    audio = tuple(frame(spectral(True, p), True, sync=not p, padding=n)
                  for n in range(8) for p in (False, True))
    yield 'ace', ace_track(audio, 6, 96000), 48000, itertools.product((2, 8), (1, 2, 4, 8), (1, 2, 4, 8))
    for name, clock in [('176400', 44100), ('192000-pbr', 48000), ('192000-long', 48000)]:
        yield name, track(root / f'objects-{name}.dtsuhd'), clock, [(8, 4, 2), (8, 8, 4)]
    for name, channels, rate in [('stereo', 2, 48000), ('96', 2, 96000), ('parallel', 6, 48000),
                                 ('delay', 6, 48000), ('switch', 8, 48000)]:
        t = standalone(root / f'xll-{name}.dts', channels, rate)
        lanes = (2, 8) if max(map(len, t.samples)) <= 8156 else (8,)
        yield 'xll-' + name, t, 48000, [(n, 1, 0) for n in lanes]
    for rate in (32000, 44100, 48000):
        yield f'lbr-{rate}', express(rate), rate, [(2, 1, 0)]
    yield 'lbr-6144', express(48000, flags=4), 32000, [(2, 1, 0)]


def verify(args, root):
    kodi, media3 = references(args, root)
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for name, t, clock, modes in cases(root):
        codec = t.fourcc.decode()
        uhd = codec in ('dtsx', 'dtsy')
        fragmented = name in ('ace', '192000-pbr', 'xll-switch', 'lbr-6144')
        container = root / f'{name}.mp4'
        container.write_bytes((mp4 if uhd else movie)(pcm_track(), t, fragmented=fragmented, fragment_size=2)[0])
        base, records = packets(args.ffprobe, container)
        if len(records) != len(t.samples):
            raise AssertionError(f'{name}: unexpected FFprobe packet count')
        # ExSS is supplied as raw AUs, so these checks also run with the default streams build.
        raw = b''.join(t.samples)
        source = container if uhd else root / f'{name}.es'
        if not uhd:
            source.write_bytes(raw)
        for lanes, count, delay in modes:
            fmt = 'dts-uhd' if uhd else ('dts-hd' if lanes == 8 else 'dts-hd-2ch')
            options = ['--coded-stream', '1', '--carrier-channels', str(lanes),
                       '--bursts-per-au', str(count), '--delay-factor', str(delay)] if uhd else []
            label = f'{name}-{lanes}-{count}-{delay}'
            dst = root / f'{label}.iec'
            info = json.loads(subprocess.check_output([args.tool, 'pack', fmt, source, dst,
                                                       '--chunk-frames', '257', *options]))
            wire = dst.read_bytes()
            expected = dict(carrier_rate_hz=clock * 4, carrier_channels=lanes, access_units=len(records),
                            bursts=len(records) * count, bytes=len(wire), carrier_frames=len(wire) // (2 * lanes))
            if any(info[key] != value for key, value in expected.items()):
                raise AssertionError(f'{label}: inconsistent carrier report {info}')
            restored = b''.join(receive(wire, clock * 4, lanes, count, delay, base, records))
            if codec != 'dtsy':
                mime = {'dtsl': 'hd', 'dtse': 'hd;profile=lbr', 'dtsx': 'uhd;profile=p2'}[codec]
                rows = subprocess.check_output(media3, input=restored).decode().splitlines()
                expected_rows = [f'{p["size"]} {int(base * p["duration"] * 1000000)} {t.rate} audio/vnd.dts.{mime}'
                                 for p in records]
                if rows != expected_rows:
                    raise AssertionError(f'{label}: Media3 headers differ: {rows} vs {expected_rows}')
            if codec == 'dtsl':
                period = 2 * lanes * clock * base * records[0]['duration']
                reference = subprocess.check_output([kodi, str(period), *(p['size'] for p in records)], input=raw)
                if wire != reference:
                    raise AssertionError(f'{label}: differs from Kodi PackDTSHD')
            stats.setdefault(codec, Counter()).update(configs=1, aus=len(records), bursts=info['bursts'],
                                                      carrier_bytes=len(wire), payload_bytes=len(restored))
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--refs', type=Path, required=True, help='local directory containing kodi/ and media3/')
    parser.add_argument('--android-jar', type=Path, required=True, help='Android SDK platform android.jar')
    parser.add_argument('--ffprobe', default='ffprobe')
    parser.add_argument('--cxx', default='c++')
    args = parser.parse_args()
    print(subprocess.check_output([args.ffprobe, '-version'], text=True).splitlines()[0])
    with tempfile.TemporaryDirectory() as tmp:
        verify(args, Path(tmp))
