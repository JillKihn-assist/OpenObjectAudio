#!/usr/bin/env python3
"""Extract TS 103 190-2 Annex A.2.1 signed ISF matrices from the pinned local ZIP."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import re
from zipfile import ZipFile

from extract_etsi_tables import checked

PIN = Path(__file__).resolve().parents[1] / "third_party/etsi/isf-pinned.json"
FORMATS = [(3, 1, 0, 0), (5, 3, 0, 0), (7, 3, 0, 0),
           (9, 5, 0, 0), (7, 5, 3, 0), (15, 9, 5, 1)]
MODES = ("2", "5", "7", "9", "502", "504", "702", "704", "902", "904")


def output_labels(mode):
    # A.27 defines speaker identities. The attachment gives each mode its own
    # compact column order: 902 places its screens before Tl/Tr, 904 after the four tops.
    stereo = ["left", "right"]
    five = stereo + ["centre", "left_surround", "right_surround"]
    seven = five + ["left_back", "right_back"]
    screens = ["left_screen", "right_screen"]
    top_two = ["top_left", "top_right"]
    top_four = ["top_front_left", "top_front_right", "top_back_left", "top_back_right"]
    return {
        "2": stereo, "5": five, "7": seven, "9": seven + screens,
        "502": five + top_two, "504": five + top_four,
        "702": seven + top_two, "704": seven + top_four,
        "902": seven + screens + top_two, "904": seven + top_four + screens,
    }[mode]


def extract(archive, output):
    pin = json.loads(PIN.read_text())
    data = checked(archive.read_bytes(), pin["archive_sha256"], archive)
    with ZipFile(io.BytesIO(data)) as z:
        source = checked(z.read(pin["member"]), pin["member_sha256"], pin["member"]).decode("ascii")
    header = ["// " + pin["notice"], "// Annex A.2.1. See provenance.json.",
              "#pragma once", "#include <ooa/oamd_isf.hpp>", "namespace ooa::etsi_ts103190 {"]
    for mode in MODES:
        labels = ", ".join("IsfOutputSpeaker::" + label for label in output_labels(mode))
        header.append(f"inline constexpr IsfOutputSpeaker outputs_{mode}[]{{{labels}}};")

    entries = []
    shapes = {}
    for fmt, counts in enumerate(FORMATS):
        code = "".join(map(str, counts))
        header.append(f"inline constexpr OamdIsfSlot inputs_{code}[]{{")
        for ring, count in zip(("middle", "upper", "lower", "zenith"), counts):
            for number in range(1, count + 1):
                header.append(f"    {{{fmt}, OamdRing::{ring}, {number}}},")
        header.append("};")
        for mode in MODES:
            name = f"SR{code}_to_{mode}"
            declaration = rf"float {name}\[NUM_ISF_CHAN_SR{code}\]\[NUM_SPKR_CHAN_{mode}\]\s*=\s*{{(.*?)}};"
            body = re.search(declaration, source, re.S)[1]
            rows = re.findall(r"\{([^{}]+)\}", body)
            cols = len(output_labels(mode))
            if len(rows) != sum(counts):
                raise ValueError(f"unexpected row count in {name}")
            header.append(f"inline constexpr float {name}[]{{")
            for row in rows:
                literals = [v.strip() for v in row.split(",")]
                if len(literals) != cols or not all(re.fullmatch(r"[+-]?\d+\.\d+e[+-]\d+f", v) for v in literals):
                    raise ValueError(f"unexpected column data in {name}")
                header.append("    " + ", ".join(literals) + ",")
            header.append("};")
            entries.append(f"    {{inputs_{code}, outputs_{mode}, {name}}},")
            shapes[name] = [len(rows), cols]

    header += ["inline constexpr OamdIsfMatrixView isf_matrices[]{", *entries, "};",
               "} // namespace ooa::etsi_ts103190", ""]
    data = "\n".join(header).encode("ascii")
    output.mkdir(parents=True, exist_ok=True)
    (output / "ooa_etsi_isf_tables.hpp").write_bytes(data)
    provenance = {**pin, "generated_header_sha256": hashlib.sha256(data).hexdigest(), "dimensions": shapes}
    (output / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.archive, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")
