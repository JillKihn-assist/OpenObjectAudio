# SPDX-License-Identifier: Apache-2.0
"""Re-encode the authored spectral vectors with the pinned MPEG-H FD tables."""
import argparse
import json
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from author_mpegh_fdp import Writer  # noqa: E402
from extract_mpegh_aac import PIN, Tables, extract, read_source  # noqa: E402
from fixtures import mpegh_fdp_vectors as vectors  # noqa: E402
from fixtures.mpegh_fd import align  # noqa: E402


def check(source, work):
    extract(source, work / "generated")
    raw = read_source(source, json.loads(PIN.read_bytes())).encode("utf-8")
    aactab = work / "aactab.c"
    aactab.write_bytes(raw)
    tables = Tables(aactab)
    aactab.write_bytes(raw[:-1])
    try:
        extract(aactab, work / "invalid")
    except ValueError:
        pass
    else:
        raise ValueError("accepted a modified FFmpeg table source")

    # The spectra already carry the closed-loop quantizer's results.
    # Rebuilding the payloads needs neither the optional predictor ROM nor NumPy.
    total = 0
    for name in ("VOICED", "SWITCHES", "NARROW", "TRANSITIONS", "ORDER", "LIMITS", "ROUNDING"):
        writer = Writer(tables)
        for index, (payload, frame) in enumerate(getattr(vectors, name)):
            # Only SWITCHES continues arithmetic history from AU 1.
            reset = name != "SWITCHES" or index < 2
            encoded = align(writer.frame(frame, reset=(reset, reset)))
            if encoded != bytes.fromhex(payload):
                raise ValueError(f"{name} AU {index}: spectral payload differs")
            total += 1
    print(f"{total} MPEG-H FD access units reproduced byte for byte")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="FFmpeg 9.0.2 archive or libavcodec/aactab.c")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        check(args.source, Path(directory))
