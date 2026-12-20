#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build AC-4 ASF Huffman trees from the pinned local TS 103 190-1 ZIP."""
import argparse
import io
import json
from pathlib import Path
import re
from zipfile import ZipFile

from extract_etsi_tables import checked

PIN = json.loads((Path(__file__).resolve().parents[1] / "third_party/etsi/ac4-asf-pinned.json").read_text("utf-8"))
HEADER = "ooa_ac4_asf.hpp"
# Table A.1 holds scale factors. A.2 through A.12 hold spectral books 1 through 11.
SIZES = (121, 81, 81, 81, 81, 81, 81, 64, 64, 169, 169, 289)


def array(source, name, size):
    match = re.search(rf"const int(?:32)? {name}\[{size}\]\s*=\s*{{([^}}]*)}};", source)
    if not match:
        raise ValueError(f"missing {name}[{size}]")
    values = [int(field, 0) for field in match[1].strip().rstrip(",").split(",")]
    if len(values) != size:
        raise ValueError(f"{name}: expected {size} entries")
    return values


def emit(source):
    roots, tree = [], []
    for book, size in enumerate(SIZES):
        name = f"ASF_HCB_{book or 'SCALEFAC'}"
        lengths = array(source, name + "_LEN", size)
        codes = array(source, name + "_CW", size)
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

    lines = [f"// {PIN['standard']}, {PIN['reference']}. See ooa-ac4-asf.json.", f"// {PIN['notice']}",
             "#pragma once", "#include <cstdint>", "", "namespace ooa::ac4::asf {",
             "// Root 0 selects scale factors, 1..11 select spectral books. A leaf encodes -1 - index.",
             "inline constexpr unsigned roots[12]{" + ", ".join(map(str, roots)) + "};",
             "inline constexpr std::int16_t tree[][2]{"]
    for i in range(0, len(tree), 8):
        lines.append("    " + " ".join(f"{{{a}, {b}}}," for a, b in tree[i:i + 8]))
    lines += ["};", "} // namespace ooa::ac4::asf", ""]
    return "\n".join(lines).encode("ascii")


def extract(archive, output):
    data = checked(archive.read_bytes(), PIN["archive_sha256"], archive)
    with ZipFile(io.BytesIO(data)) as z:
        source = checked(z.read(PIN["member"]), PIN["member_sha256"], PIN["member"])
    header = checked(emit(source.decode("ascii")), PIN["header_sha256"], HEADER)
    receipt = PIN.copy()
    receipt["output_sha256"] = {HEADER: receipt.pop("header_sha256")}
    output.mkdir(parents=True, exist_ok=True)
    (output / HEADER).write_bytes(header)
    (output / "ooa-ac4-asf.json").write_bytes((json.dumps(receipt, indent=2) + "\n").encode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.archive, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")
