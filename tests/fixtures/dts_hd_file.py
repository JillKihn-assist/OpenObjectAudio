# SPDX-License-Identifier: Apache-2.0
"""DTS-HD file framing and indexed presentation clocks, ATSC A/103 Annex E."""
from struct import pack


def chunk(tag, payload):
    return pack('>8sQ', tag, len(payload)) + payload


def aupr(index, count, rate, block, delay, length, groups=2, flags=0):
    timing = pack('>BH', index, flags) + rate.to_bytes(3, 'big') + pack('>IH', count, block)
    return chunk(b'AUPR-HDR', timing + length.to_bytes(5, 'big') + pack('>HH3x', groups, delay))


def programmes(data, headers, *, before=None, count=None, flags=16, exss=1, metadata=b'', decoy=b''):
    """Keep header order independent of programme ID. Return file bytes and the STRMDATA payload offset."""
    if count is None:
        count = len(headers)
    if before is None:
        before = len(headers)
    header = pack('>IBIBHBB2x', 0, 128, 0, 1, flags, count, exss - 1)
    prefix = chunk(b'DTSHDHDR', header) + metadata + b''.join(headers[:before])
    suffix = b''.join(headers[before:])
    if decoy:
        prefix += chunk(b'BEFORE__', decoy)
        suffix = chunk(b'AFTER___', decoy) + suffix
    data += bytes(-len(data) % 4)
    return prefix + chunk(b'STRMDATA', data) + suffix, len(prefix) + 16
