#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract the 48 kHz MPEG-H FD tables from a local FFmpeg release or its aactab.c."""
import argparse
from bisect import bisect_left
from hashlib import sha256
import io
import json
from pathlib import Path
import re
import tarfile

PIN = Path(__file__).resolve().parents[1] / "third_party/ffmpeg/mpegh-aac-pinned.json"
HEADER = "ooa_mpegh_aac.hpp"
RECEIPT = "ooa-mpegh-aac.json"

# The 48 kHz entries of the two frequency-indexed pointer tables are
# static arrays in aactab.c. Only those two rows enter the decoder.
ARRAYS = {
    "long_offsets": "swb_offset_1024_48",
    "short_offsets": "swb_offset_128_48",
    "scalefactor_code": "ff_aac_scalefactor_code",
    "scalefactor_bits": "ff_aac_scalefactor_bits",
    "keys": "ff_aac_ac_hash_m",
    "fallback": "ff_aac_ac_lookup_m",
    "msb": "ff_aac_ac_msb_cdfs",
    "lsb": "ff_aac_ac_lsb_cdfs",
}


def read_source(path, pin):
    data = Path(path).read_bytes()
    if sha256(data).hexdigest() == pin["archive_sha256"]:
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:xz") as archive:
            data = archive.extractfile(pin["source"]).read()
    if sha256(data).hexdigest() != pin["source_sha256"]:
        raise ValueError(f"{path}: expected the pinned {pin['source']} or release archive (SHA-256 mismatch)")
    return data.decode("utf-8")


def declarations(source):
    # Preserve the original integer types, array dimensions and initializers.
    for name, symbol in ARRAYS.items():
        match = re.search(r"const (uint\d+_t) " + symbol + r"(\[.*? = \{.*?\});", source, re.S)
        if not match:
            raise ValueError(f"missing FFmpeg table: {symbol}")
        yield name, match[1], match[2]


def emit(source, pin):
    notice = source[:source.index("*/") + 2]
    lines = [notice, f"// {pin['archive_url']} ({pin['source']})",
             "// Selected and scoped by tools/extract_mpegh_aac.py for MPEG-H FD.",
             "#pragma once", "#include <cstdint>", "", "namespace ooa::mpegh::aac {"]
    for name, kind, initializer in declarations(source):
        lines.append(f"constexpr std::{kind} {name}{initializer};")
    lines.extend(["} // namespace ooa::mpegh::aac", ""])
    return "\n".join(lines).encode("utf-8")


def extract(source, output):
    pin = json.loads(PIN.read_bytes())
    header = emit(read_source(source, pin), pin)
    if sha256(header).hexdigest() != pin["output_sha256"]:
        raise ValueError(f"{HEADER} SHA-256 mismatch")
    output.mkdir(parents=True, exist_ok=True)
    (output / HEADER).write_bytes(header)
    (output / RECEIPT).write_bytes((json.dumps(pin, indent=2) + "\n").encode("utf-8"))


class Tables:
    """Probability model and VLCs shared by the offline Python vector tools."""

    def __init__(self, path):
        source = read_source(path, json.loads(PIN.read_bytes()))
        values = {name: [int(x, 0) for x in re.findall(r"0x[0-9a-fA-F]+|[0-9]+", decl.split("=", 1)[1])]
                  for name, _, decl in declarations(source)}
        self.long_offsets, self.short_offsets = values["long_offsets"], values["short_offsets"]
        self.keys, self.fallback = values["keys"], values["fallback"]
        self.msb, self.lsb = values["msb"], values["lsb"]
        codes = zip(values["scalefactor_code"], values["scalefactor_bits"])
        self.scale_code = {i - 60: f"{code:0{width}b}" for i, (code, width) in enumerate(codes)}
        self.scale_delta = {word: value for value, word in self.scale_code.items()}

    def model(self, context):
        index = bisect_left(self.keys, context << 8)
        key = self.keys[index]
        row = key & 255 if key >> 8 == context else self.fallback[index]
        return self.msb[17 * row:17 * (row + 1)]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.source, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")
