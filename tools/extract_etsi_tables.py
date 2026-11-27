#!/usr/bin/env python3
"""Extract the pinned ETSI TS 103 420 tables from a local ZIP."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import struct
from zipfile import ZipFile

PIN = Path(__file__).resolve().parents[1] / "third_party/etsi/pinned.json"
TREE_SIZES = {
    "joc_huff_code_coarse_generic": 95,
    "joc_huff_code_fine_generic": 191,
    "joc_huff_code_coarse_coeff_sparse": 95,
    "joc_huff_code_fine_coeff_sparse": 191,
    "joc_huff_code_5ch_pos_index_sparse": 4,
    "joc_huff_code_7ch_pos_index_sparse": 6,
}


def checked(data, digest, what):
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"{what} SHA-256 mismatch")
    return data


def extract(archive, output):
    pin = json.loads(PIN.read_text())
    data = checked(archive.read_bytes(), pin["archive_sha256"], archive)
    with ZipFile(io.BytesIO(data)) as z:
        source = checked(z.read(pin["member"]), pin["member_sha256"], pin["member"]).decode("ascii")
    header = ["// ETSI TS 103 420 V1.2.1 Annex A.1 Huffman trees and section 7.4 QWIN. See provenance.json.",
              "#pragma once", "#include <array>", "", "namespace ooa::etsi_ts103420 {"]
    tables = {}
    for name, size in TREE_SIZES.items():
        body = re.search(r"const int " + name + r"\[\]\[2\]\s*=\s*\{(.*?)\};", source, re.S)[1]
        rows = [tuple(map(int, pair)) for pair in re.findall(r"\{\s*(-?\d+),\s*(-?\d+)\s*\}", body)]
        if len(rows) != size:
            raise ValueError(f"{name} has {len(rows)} nodes, expected {size}")
        tables[name] = rows
        header.append(f"inline constexpr std::array<std::array<int, 2>, {size}> {name}{{{{")
        header.extend(f"    {{{a}, {b}}}," for a, b in rows)
        header.append("}};")
    body = re.search(r"const float prot64\[640\]\s*=\s*\{(.*?)\};", source, re.S)[1]
    literals = re.findall(r"[+-]?\d+\.\d+e[+-]\d+f", body)
    if len(literals) != 640:
        raise ValueError("expected 640 prot64 entries")
    tables["prot64"] = [struct.unpack("!f", struct.pack("!f", float(s[:-1])))[0] for s in literals]
    header += ["inline constexpr std::array<float, 640> prot64{",
               *("    " + s + "," for s in literals), "};", "} // namespace ooa::etsi_ts103420", ""]
    output.mkdir(parents=True, exist_ok=True)
    outputs = {"ooa_etsi_tables.hpp": "\n".join(header), "tables.json": json.dumps(tables) + "\n"}
    pin["output_sha256"] = {}
    for filename, contents in outputs.items():
        data = contents.encode("ascii")
        (output / filename).write_bytes(data)
        pin["output_sha256"][filename] = hashlib.sha256(data).hexdigest()
    pin["prot64_format"] = "C float literals, IEEE 754 binary32"
    (output / "provenance.json").write_text(json.dumps(pin, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.archive, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")
