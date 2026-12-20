#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check authored MPEG-H LC beds against cosine synthesis and FFmpeg 9.1 USAC projections."""
import json
import struct
import subprocess

from verify_mpegh_history import main
from verify_mpegh_signal import align_usac
from coded_mp4_fixture import full
from fixtures import mpegh_explicit as explicit
from fixtures.mpegh_bed import CODES, ELEMENTS, LAYOUTS, bins, compare, config, frames, reference
from fixtures.mpegh_fd import align, bits
from mpegh_mp4 import SYNC, packet, wrap


# Coded order, including the two SCEs for stereo and the different
# upper rear azimuths in CICP 16 and 19.
POSITIONS = {
    1: (2,),
    2: (0, 1),
    3: (0, 1, 2),
    4: (0, 1, 2, 10),
    5: (0, 1, 2, 4, 5),
    6: (0, 1, 2, 3, 4, 5),
    7: (0, 1, 2, 3, 4, 5, 15, 16),
    9: (0, 1, 10),
    10: (0, 1, 4, 5),
    11: (0, 1, 2, 3, 4, 5, 10),
    12: (0, 1, 2, 3, 4, 5, 8, 9),
    14: (0, 1, 2, 3, 4, 5, 17, 18),
    16: (0, 1, 2, 3, 4, 5, 17, 18, 30, 31),
    19: (0, 1, 2, 3, 8, 9, 13, 14, 17, 18, 20, 21),
}


def project(sequence, frequencies, au, payload):
    """Extract only the fields shared by these two authored AUs and USAC."""
    data = bits(payload)
    pos = 1
    slots = iter(frequencies)
    elements = []
    for kind in sequence:
        if kind == 'P':
            shared = data[pos:pos+16]
            pos += 17  # Omit common_ltpf.
        elif kind == 'S':
            shared = data[pos:pos+2]
            pos += 2
        else:
            # FFmpeg 9.1 reads core_mode and tns_data_present for LFE
            # through its single-channel path. MPEG-H omits both.
            shared = '00'
        for _ in range(2 if kind == 'P' else 1):
            k = next(slots)
            gain_end = pos + (8 if kind == 'P' else 8 + 9)  # Gain and any individual ICS.
            shared += data[pos:gain_end]
            start = gain_end + 3  # Skip LTPF, FDP or previous alias, current alias.
            deltas = 0 if k == 1 else 3
            # Scale deltas, optional arithmetic reset, arithmetic code, sign, FAC.
            pos = start + deltas + au + len(CODES[k][au]) + 2
            shared += data[start:pos]
        elements.append(shared)
    if not 0 <= len(data) - pos < 8 or '1' in data[pos:]:
        raise ValueError(f'{sequence}, AU {au}: unexpected payload boundary')
    shared = data[0] + ''.join(elements)
    return align_usac(shared, len(shared) - 2)


def usac(positions, sequence, frequencies, aus):
    def descriptor(tag, payload):
        return bytes([tag, len(payload)]) + payload

    # AudioSpecificConfig, AOT 42, 48 kHz, 1024, no SBR. Both
    # channelConfiguration and channelConfigurationIndex are zero.
    tags = {'S': '0000', 'P': '0100', 'F': '10'}
    header = '11111' '001010' '0011' '0000' '00011' '001' '00000'
    header += f'{len(positions):05b}' + ''.join(f'{p:05b}' for p in positions)
    count = len(sequence) - 1
    elements = f'{count:04b}' if count < 15 else '1111' + f'{count-15:08b}'
    asc = align(header + elements + ''.join(tags[e] for e in sequence) + '0')
    decoder = descriptor(4, b'\x40\x15' + bytes(11) + descriptor(5, asc))
    esds = full(b'esds', descriptor(3, b'\0\x01\0' + decoder + descriptor(6, b'\x02')))
    samples = [project(sequence, frequencies, i, au) for i, au in enumerate(aus)]
    return wrap(*samples, codec=b'mp4a', boxes=esds, channels=len(positions),
                sync=[True, False], edits=[])[0]


def verify(args, directory):
    results = {}
    layouts = {cicp: (POSITIONS[cicp], names) for cicp, names in LAYOUTS.items()}
    layouts.update(explicit.PRESETS)
    layouts[0] = explicit.INDICES, explicit.SPEAKERS
    for cicp, (positions, speakers) in layouts.items():
        if cicp in LAYOUTS:
            cfg, aus, expected = config(cicp), frames(cicp), reference(cicp)
            sequence, frequencies = ELEMENTS[cicp], bins(cicp)
        else:
            cfg = explicit.config(positions, preset=cicp or None)
            aus = [explicit.au(positions, i) for i in (0, 1)]
            expected = explicit.reference(positions)
            sequence = ''.join('F' if p == 3 else 'S' for p in positions)
            frequencies = [1] * len(positions)
        source = directory / f'bed-{cicp}.mhas'
        source.write_bytes(SYNC + packet(1, cfg) + b''.join(packet(2, au) for au in aus))
        target = directory / f'bed-{cicp}.f32le'
        report = json.loads(subprocess.check_output([args.streams, 'decode', 'mpegh-fd', source, target]))
        if (report['cicp_layout'], report['cicp_speakers'], report['speakers']) != (
                cicp, list(positions), list(speakers)):
            raise ValueError(f'CICP {cicp}: unexpected native speaker order')
        native = target.read_bytes()
        result = dict(speakers=speakers, cicp_speakers=positions, samples_per_channel=len(expected),
                      native_vs_cosine=compare(cicp, native, expected, speakers=speakers))
        results[cicp] = result
        # ISO/IEC 23003-3 Table 74. CICP 18 includes speaker indices
        # 41 and 42, outside the five bits of bsOutputChannelPos.
        if max(positions) > 31:
            result['usac_unavailable'] = 'speaker indices exceed the 5-bit bsOutputChannelPos field'
            continue
        # Only OOA reads the original MPEG-H stream. FFmpeg receives
        # repacked USAC spectra and emits the channels in coding order.
        # This comparison covers PCM, not FFmpeg speaker assignment.
        media = directory / f'bed-{cicp}.usac.m4a'
        media.write_bytes(usac(positions, sequence, frequencies, aus))
        external = subprocess.check_output([args.ffmpeg, '-v', 'error', '-xerror', '-channel_order', 'coded',
                                            '-i', media, '-map', '0:1', '-f', 'f32le', 'pipe:1'])
        result['usac_vs_cosine'] = compare(cicp, external, expected, speakers=speakers)
        rows = list(struct.iter_unpack(f'<{len(speakers)}f', external))
        result['native_vs_usac'] = compare(cicp, native, rows, speakers=speakers)
    return results


if __name__ == '__main__':
    main(__doc__, verify)
