#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract Core decoder tables from a local ETSI TS 102 114 V1.6.1 PDF."""
import argparse
from decimal import Decimal
import hashlib
import json
from pathlib import Path
import re
import subprocess

import dts_huffman
from extract_etsi_tables import checked

PIN = json.loads((Path(__file__).resolve().parents[1] / "third_party/etsi/dts-pinned.json").read_text(encoding="utf-8"))
STANDARD, SOURCE = PIN["standard"], PIN["source_url"]
PDF_SHA256, NOTICE = PIN["pdf_sha256"], PIN["notice"]


def indexed_rows(text, clause, width, size):
    """Unpack side-by-side groups by printed index, skipping repeated page headings."""
    start = re.search(rf"^{re.escape(clause)}[ \t]+[^\n]*$", text, re.M)
    if not start:
        raise ValueError(f"missing {clause}")
    body = re.split(r"^D\.\d", text[start.end():], maxsplit=1, flags=re.M)[0]
    rows = {}
    for line in body.splitlines():
        fields = line.split()
        if not fields or not fields[0].isdigit() or fields[1:2] == ["ETSI"]:
            continue
        if len(fields) % width:
            raise ValueError(f"{clause}: incomplete row {line}")
        for offset in range(0, len(fields), width):
            index = int(fields[offset])
            if index in rows:
                raise ValueError(f"{clause}: duplicate index {index}")
            rows[index] = fields[offset + 1:offset + width]
    if sorted(rows) != list(range(size)):
        raise ValueError(f"{clause}: expected indices 0 through {size - 1}")
    return [rows[i] for i in range(size)]


def tables(text):
    # D.1 gives linear levels and dB. D.2.1 gives exact Q22 and nominal decimal steps.
    # Table 5-7 marks RATE=31 (the sole selector for D.2.2) as invalid.
    for clause, name, size, valid in (
        ("D.1.1", "scale6", 64, 63), ("D.1.2", "scale7", 128, 125),
        ("D.2.1", "lossyStepQ22", 32, 27),
    ):
        rows = indexed_rows(text, clause, 3, size)
        if any(row != ["invalid", "invalid"] for row in rows[valid:]):
            raise ValueError(f"{clause}: unexpected reserved indices")
        yield name, "int", [str(int(row[0])) for row in rows[:valid]]

    # Reconstruct the half-dB gain grid before the table's six-digit rounding.
    # Index 24 is exactly 1562.5 units and rounds to even.
    joint = []
    for i, (printed,) in enumerate(indexed_rows(text, "D.3", 2, 129)):
        units = round(Decimal(10) ** (Decimal(i - 64) / 40) * 15625)
        gain = Decimal(units) / 15625
        if Decimal(f"{gain:.6g}") != Decimal(printed.replace(",", ".")):
            raise ValueError(f"D.3: inconsistent joint gain at index {i}")
        joint.append(str(round(gain * (1 << 17))))
    yield "jointQ17", "int", joint
    fir = indexed_rows(text, "D.8", 5, 512)
    for column, name in enumerate(("perfect", "nonperfect", "lfe64", "lfe128")):
        yield name, "double", [row[column] for row in fir]


def extract(pdf, output):
    data = checked(pdf.read_bytes(), PDF_SHA256, pdf)
    text = subprocess.check_output(["pdftotext", "-layout", "-enc", "UTF-8", "-", "-"],
                                   input=data).decode("utf-8")
    annex = text.rpartition("Annex D (normative):")[-1]
    header = [f"// {STANDARD}, Annex D. See provenance.json.", f"// {NOTICE}",
              "#pragma once", "#include <array>", "#include <cstdint>", "",
              "namespace ooa::dts::tables {"]
    for name, kind, values in tables(annex):
        if kind == "double":
            if any(not re.fullmatch(r"-?\d,\d+e[+-]\d+", v) for v in values):
                raise ValueError(f"{name}: invalid coefficient")
            values = [v.replace(",", ".") for v in values]
        header.append(f"inline constexpr std::array<{kind}, {len(values)}> {name}{{")
        for i in range(0, len(values), 4):
            header.append("    " + ", ".join(values[i:i + 4]) + ",")
        header.append("};")
    header += [dts_huffman.emit(text), "} // namespace ooa::dts::tables", ""]
    result = "\n".join(header).encode("ascii")
    provenance = {
        "standard": STANDARD, "reference": "Annex D.1, D.2.1, D.3, D.5 and D.8",
        "source_url": SOURCE, "pdf_sha256": PDF_SHA256, "notice": NOTICE,
        "huffman_corrections": dts_huffman.CORRECTIONS,
        "jointQ17": "Reconstruction: round(2^17 * round(15625 * 10^((index-64)/40)) / 15625), ties to even. "
                    "The intermediate gain matches D.3 to six significant digits.",
        "output_sha256": {"ooa_dts_tables.hpp": hashlib.sha256(result).hexdigest()},
    }
    output.mkdir(parents=True, exist_ok=True)
    (output / "ooa_dts_tables.hpp").write_bytes(result)
    (output / "provenance.json").write_bytes((json.dumps(provenance, indent=2) + "\n").encode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pdf", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.pdf, args.output)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
