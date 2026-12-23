#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract the E-AC-3 AHT vector quantizers from a local ETSI TS 102 366 V1.4.1 PDF."""
import argparse
import json
from pathlib import Path
import re
import subprocess

from extract_etsi_tables import checked

PIN = json.loads((Path(__file__).resolve().parents[1] / "third_party/etsi/eac3-aht-pinned.json").read_bytes())
HEADER = "ooa_eac3_aht.hpp"


def emit(text):
    sections = re.split(r"Table E\.3\.[1-7]:\s+VQ table for hebap ([1-7])", text)
    tables = dict(zip(map(int, sections[1::2]), sections[2::2]))
    lines = [f"// {PIN['standard']}, {PIN['reference']}. See ooa-eac3-aht.json.", f"// {PIN['notice']}",
             "#pragma once", "#include <cstdint>", "", "namespace ooa::eac3::aht_vq {",
             "constexpr std::int16_t vectors[][6]{"]
    offsets, total = [0], 0
    for hebap, bits in enumerate((2, 3, 4, 5, 7, 8, 9), 1):
        offsets.append(total)
        rows = [row.split() for row in tables[hebap].splitlines() if "0x" in row]
        if len(rows) != 1 << bits:
            raise ValueError(f"Table E.3.{hebap}: unexpected number of vectors")
        for index, row in enumerate(rows):
            if int(row[0]) != index or len(row) != 7:
                raise ValueError(f"Table E.3.{hebap}: invalid vector {index}")
            # The standard prints 16-bit two's complement hexadecimal.
            vector = [int(x, 16) for x in row[1:]]
            lines.append("    {" + ", ".join(str((x ^ 0x8000) - 0x8000) for x in vector) + "},")
        total += len(rows)
    lines += ["};", "constexpr unsigned offsets[]{" + ", ".join(map(str, offsets)) + "};",
              "} // namespace ooa::eac3::aht_vq", ""]
    return "\n".join(lines).encode("ascii")


def extract(pdf, output):
    data = checked(pdf.read_bytes(), PIN["pdf_sha256"], pdf)
    text = subprocess.check_output(["pdftotext", "-layout", "-f", "175", "-l", "191", "-enc", "UTF-8", "-", "-"],
                                   input=data)
    header = checked(emit(text.decode("utf-8")), PIN["header_sha256"], HEADER)
    receipt = dict(PIN, output_sha256={HEADER: PIN["header_sha256"]})
    output.mkdir(parents=True, exist_ok=True)
    (output / HEADER).write_bytes(header)
    (output / "ooa-eac3-aht.json").write_bytes((json.dumps(receipt, indent=2) + "\n").encode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pdf", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.pdf, args.output)
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
