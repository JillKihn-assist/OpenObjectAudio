#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Decode the base channels of a raw AC-3/E-AC-3 file to a float32 WAVE file.

Run with the installed package on PYTHONPATH:
  PYTHONPATH=SDK/share/OpenObjectAudio/python python3 python_decode.py \
      --library SDK/lib/libooa.so [--programme N] input.ec3 output.wav
"""
import argparse
from pathlib import Path
import struct
import sys

import ooa


def write_wave(path, rate, planes):
    """Interleaves planes in their delivered order; the WAVE header carries no channel mask."""
    frames = len(planes[0])
    data = bytearray()
    for index in range(frames):
        for plane in planes:
            data += struct.pack("<f", plane[index])
    fmt = struct.pack("<HHIIHH", 3, len(planes), rate, rate * 4 * len(planes), 4 * len(planes), 32)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
    Path(path).write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--library", required=True, help="path to the installed libooa shared library")
    parser.add_argument("--programme", type=int, default=0, help="independent programme ID (0-7)")
    parser.add_argument("input")
    parser.add_argument("output")
    args = parser.parse_args()

    library = ooa.Library(args.library)
    print(f"libooa {library.version}, ABI {library.abi[0]}.{library.abi[1]}")
    config, planes = None, None
    try:
        with library.decoder(programme=args.programme) as decoder:
            for event in decoder.decode(ooa.read_chunks(args.input)):
                if isinstance(event, ooa.StreamConfig):
                    if config is not None:
                        raise SystemExit("the configuration changed; this example writes one WAVE file")
                    config = event
                    planes = [[] for _ in config.speakers]
                    names = ", ".join(speaker.name for speaker in config.speakers)
                    print(f"programme {config.programme}: {config.sample_rate} Hz, {names}")
                else:
                    for target, plane in zip(planes, event.planes):
                        target.extend(plane)
    except ooa.Error as error:
        print(f"decoding failed: {error}", file=sys.stderr)
        if error.diagnostic:
            print(error.diagnostic, file=sys.stderr)
        return 1
    if config is None:
        print("the input produced no audio", file=sys.stderr)
        return 1
    write_wave(args.output, config.sample_rate, planes)
    peak = max((max(map(abs, plane)) for plane in planes if plane), default=0.0)
    print(f"wrote {len(planes[0])} samples per channel to {args.output}, peak {peak:.4f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
