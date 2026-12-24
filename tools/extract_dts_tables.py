#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract Core and Express tables from a local ETSI TS 102 114 V1.6.1 PDF."""
import argparse
from decimal import Decimal
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess

import dts_huffman
import extract_dts_lbr
from extract_etsi_tables import checked

PIN = json.loads((Path(__file__).resolve().parents[1] / "third_party/etsi/dts-pinned.json").read_text(encoding="utf-8"))
STANDARD, SOURCE = PIN["standard"], PIN["source_url"]
PDF_SHA256, NOTICE = PIN["pdf_sha256"], PIN["notice"]


def indexed_rows(text, clause, width, size, first=0):
    """Unpack side-by-side groups by printed index, skipping repeated page headings."""
    start = re.search(rf"^{re.escape(clause)}[ \t]+[^\n]*$", text, re.M)
    if not start:
        raise ValueError(f"missing {clause}")
    body = re.split(r"^D\.\d", text[start.end():], maxsplit=1, flags=re.M)[0]
    indices = range(first, first + size)
    if indices[-1] >= 1000:
        # ETSI groups thousands with a space in printed coefficient numbers.
        body = re.sub(r"(?<!\S)(\d) (\d{3})(?!\S)", r"\1\2", body)
    rows = {}
    for line in body.splitlines():
        fields = line.split()
        if not fields or not fields[0].isdigit() or fields[1:2] == ["ETSI"]:
            continue
        if len(fields) % width:
            raise ValueError(f"{clause}: incomplete row {line}")
        for offset in range(0, len(fields), width):
            index = int(fields[offset])
            values = fields[offset + 1:offset + width]
            # D.9 repeats coefficient 160 verbatim on page 269.
            if rows.setdefault(index, values) != values:
                raise ValueError(f"{clause}: conflicting entries at index {index}")
    if sorted(rows) != list(indices):
        raise ValueError(f"{clause}: expected indices {first} through {indices[-1]}")
    return [rows[i] for i in indices]


def tables(text):
    # D.1 gives linear levels and dB. D.2 gives exact Q22 and nominal decimal steps.
    # XBR subband assembly selects D.2.2 independently of the Core rate (Table 6-16).
    for clause, name, size, valid in (
        ("D.1.1", "scale6", 64, 63), ("D.1.2", "scale7", 128, 125),
        ("D.2.1", "lossyStepQ22", 32, 27), ("D.2.2", "losslessStepQ22", 32, 27),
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
    yield "x96", "double", [row[0] for row in indexed_rows(text, "D.9", 2, 1024, first=1)]


def vq_header(path):
    data = checked(path.read_bytes(), PIN["vq"]["sha256"], path)
    lines = ["// DTS Core ADPCM (Q13) and high-frequency subband (Q4) responses.",
             "// XLL reference LFE impulse response (Q23).",
             "#pragma once", "#include <cstdint>", "", "namespace ooa::dts::tables {"]
    for name, count, width, fmt in (("adpcm", 4096, 4, "h"), ("highFreq", 1024, 32, "b")):
        bits = struct.calcsize(fmt) * 8
        size = count * width * (bits // 8)
        lines.append(f"inline constexpr std::int{bits}_t {name}[{count}][{width}]{{")
        for row in struct.iter_unpack(f"<{width}{fmt}", data[:size]):
            lines.append("    {" + ", ".join(map(str, row)) + "},")
        lines.append("};")
        data = data[size:]
    lines.append("inline constexpr std::int32_t lfeFixed[512]{")
    for row in struct.iter_unpack("<8i", data):
        lines.append("    " + ", ".join(map(str, row)) + ",")
    lines += ["};", "} // namespace ooa::dts::tables", ""]
    return checked("\n".join(lines).encode("ascii"), PIN["vq"]["header_sha256"], "DTS VQ header")


def extract(pdf, output, vq=None):
    data = checked(pdf.read_bytes(), PDF_SHA256, pdf)
    text = subprocess.check_output(["pdftotext", "-layout", "-enc", "UTF-8", "-eol", "unix", "-", "-"],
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
    lbr = checked(extract_dts_lbr.emit(text).encode("ascii"), PIN["lbr_header_sha256"], "DTS LBR header")
    provenance = {
        "standard": STANDARD, "reference": "Annex D.1, D.2.1, D.2.2, D.3, D.5, D.8 and D.9",
        "source_url": SOURCE, "pdf_sha256": PDF_SHA256, "notice": NOTICE,
        "huffman_corrections": dts_huffman.CORRECTIONS,
        "lbr": {"reference": "Clause 9.9", "notes": extract_dts_lbr.NOTES},
        "jointQ17": "Reconstruction: round(2^17 * round(15625 * 10^((index-64)/40)) / 15625), ties to even. "
                    "The intermediate gain matches D.3 to six significant digits.",
        "output_sha256": {"ooa_dts_tables.hpp": hashlib.sha256(result).hexdigest(),
                          "ooa_dts_lbr.hpp": PIN["lbr_header_sha256"]},
    }
    output.mkdir(parents=True, exist_ok=True)
    if vq is not None:
        vectors = vq_header(vq)
        provenance["vq"] = PIN["vq"]
        provenance["output_sha256"]["ooa_dts_vq.hpp"] = hashlib.sha256(vectors).hexdigest()
        (output / "ooa_dts_vq.hpp").write_bytes(vectors)
    (output / "ooa_dts_tables.hpp").write_bytes(result)
    (output / "ooa_dts_lbr.hpp").write_bytes(lbr)
    (output / "provenance.json").write_bytes((json.dumps(provenance, indent=2) + "\n").encode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pdf", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--vq", type=Path, help="local response file from tools/measure_dts_vq.py")
    args = parser.parse_args()
    try:
        extract(args.pdf, args.output, args.vq)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
