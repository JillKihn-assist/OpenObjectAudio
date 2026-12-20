#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build AC-4 ASF, DE and DRC Huffman trees from the pinned local TS 103 190-1 ZIP."""
import argparse
import io
import json
from pathlib import Path
import re
from zipfile import ZipFile

from extract_etsi_tables import checked

PIN = json.loads((Path(__file__).resolve().parents[1] / "third_party/etsi/ac4-asf-pinned.json").read_text("utf-8"))
HEADER = "ooa_ac4_asf.hpp"
# Root order follows Tables A.1 to A.12, then A.58 to A.62. A.13 is appended at index 17.
BOOKS = (
    ("ASF_HCB_SCALEFAC", 121),
    *((f"ASF_HCB_{i}", n) for i, n in enumerate((81, 81, 81, 81, 81, 81, 64, 64, 169, 169, 289), 1)),
    ("DE_HCB_ABS_0", 32), ("DE_HCB_DIFF_0", 63),
    ("DE_HCB_ABS_1", 61), ("DE_HCB_DIFF_1", 121),
    ("DRC_HCB", 255), ("ASF_HCB_SNF", 22),
)


def array_literals(source, type_name, name, size):
    match = re.search(rf"const {type_name}(?:32)? {name}\[{size}\]\s*=\s*{{([^}}]*)}};", source)
    if not match:
        raise ValueError(f"missing {name}[{size}]")
    values = [field.strip() for field in match[1].strip().rstrip(",").split(",")]
    if len(values) != size:
        raise ValueError(f"{name}: expected {size} entries")
    return values


def huffman_tables(source, books):
    roots, tree = [], []
    for name, size in books:
        lengths = [int(v, 0) for v in array_literals(source, "int", name + "_LEN", size)]
        codes = [int(v, 0) for v in array_literals(source, "int", name + "_CW", size)]
        words = {f"{code:0{width}b}": -1 - index for index, (width, code) in enumerate(zip(lengths, codes))}
        prefixes = {word[:i] for word in words for i in range(len(word))}
        if len(words) != size or not prefixes.isdisjoint(words) or len(prefixes) != size - 1:
            raise ValueError(f"{name}: expected a complete prefix code")
        # The empty prefix sorts first. Internal links are absolute across books.
        roots.append(len(tree))
        nodes = sorted(prefixes)
        links = {prefix: index for index, prefix in enumerate(nodes, start=len(tree))}
        links.update(words)
        tree.extend((links[p + "0"], links[p + "1"]) for p in nodes)

    lines = ["// A leaf encodes -1 - index before any codebook offset.",
             "inline constexpr unsigned roots[]{" + ", ".join(map(str, roots)) + "};",
             "inline constexpr std::int16_t tree[][2]{"]
    for i in range(0, len(tree), 8):
        lines.append("    " + " ".join(f"{{{a}, {b}}}," for a, b in tree[i:i + 8]))
    return [*lines, "};"]


def emit(source):
    lines = [f"// {PIN['standard']}, {PIN['reference']}. See ooa-ac4-asf.json.", f"// {PIN['notice']}",
             "#pragma once", "#include <cstdint>", "", "namespace ooa::ac4::asf {",
             "// Roots: 0 scale factors, 1..11 spectrum, 12..15 DE (ABS_0, DIFF_0, ABS_1, DIFF_1), 16 DRC, 17 SNF.",
             *huffman_tables(source, BOOKS)]
    # Keep the original float literals so conversion to binary32 occurs
    # once in the same compiler as the decoder.
    values = array_literals(source, "float", "RANDOM_NOISE_TABLE", 256)
    lines.append("inline constexpr float random_noise[256]{")
    for i in range(0, len(values), 8):
        lines.append("    " + ", ".join(values[i:i+8]) + ",")
    lines += ["};", "} // namespace ooa::ac4::asf", ""]
    return "\n".join(lines).encode("ascii")


def read_attachment(archive, pin):
    data = checked(archive.read_bytes(), pin["archive_sha256"], archive)
    with ZipFile(io.BytesIO(data)) as z:
        return checked(z.read(pin["member"]), pin["member_sha256"], pin["member"]).decode("ascii")


def write_tables(output, pin, filename, data, record):
    header = checked(data, pin["header_sha256"], filename)
    receipt = pin.copy()
    receipt["output_sha256"] = {filename: receipt.pop("header_sha256")}
    output.mkdir(parents=True, exist_ok=True)
    (output / filename).write_bytes(header)
    (output / record).write_bytes((json.dumps(receipt, indent=2) + "\n").encode("ascii"))


def extract(archive, output):
    write_tables(output, PIN, HEADER, emit(read_attachment(archive, PIN)), "ooa-ac4-asf.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.archive, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")
