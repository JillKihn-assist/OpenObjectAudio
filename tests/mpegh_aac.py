# SPDX-License-Identifier: Apache-2.0
"""Re-encode the authored spectral vectors with the pinned MPEG-H FD tables."""
import argparse
from bisect import bisect_left
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from author_mpegh_fdp import Writer, object_metadata  # noqa: E402
from extract_mpegh_aac import Tables, extract, integers  # noqa: E402
from fixtures import mpegh_fdp_vectors as vectors  # noqa: E402
from fixtures import mpegh_hoa_fdp_vectors as hoa_vectors  # noqa: E402
from fixtures.mpegh_fd import align  # noqa: E402
from fixtures.mpegh_hoa_fdp import PLANS, hoa_metadata  # noqa: E402


def check_source(source, tables):
    # Verify the regularized interval lookup against the original exact
    # and fallback tables for every combination of history and escape level.
    with tempfile.TemporaryDirectory() as directory:
        extract(source, Path(directory))
    rom = (source / "encoder/iusace_rom.c").read_text("ascii")
    states = [key >> 8 for key in integers(rom, "iusace_ari_hash_m", hexadecimal=True)]
    exact = integers(rom, "iusace_ari_hash_m_lsb", hexadecimal=True)
    fallback = integers(rom, "iusace_ari_lookup_m", hexadecimal=True)
    msb = integers(rom, "iusace_ari_cf_m")
    for context in range(1 << 20):
        i = bisect_left(states, context)
        row = exact[i] if context == states[i] else fallback[i]
        if tables.model(context) != msb[17 * row:17 * (row + 1)]:
            raise ValueError(f"arithmetic context {context:#x}: different MSB distribution")
    print("All 1,048,576 MPEG-H FD arithmetic contexts matched the pinned source")


def check(tables):
    # The spectra already carry the closed-loop quantizer's results.
    # Rebuilding the payloads needs neither the optional predictor ROM nor NumPy.
    total = 0
    pairs = ("VOICED", "SWITCHES", "NARROW", "TRANSITIONS", "ORDER", "LIMITS", "ROUNDING")
    mono = ("MONO_LOW", "MONO_LOW_MIRROR", "MONO_HIGH", "MONO_SWITCH")
    objects = {"OBJECTS": False, "OBJECTS_BED": True}
    for name in (*pairs, *mono, *objects):
        writer = Writer(tables)
        bed = objects.get(name)
        metadata = object_metadata(bed) if bed is not None else None
        for index, (payload, frame) in enumerate(getattr(vectors, name)):
            if name in pairs:
                # Only SWITCHES continues arithmetic history from AU 1.
                reset = name != "SWITCHES" or index < 2
                encoded = align(writer.frame(frame, reset=(reset, reset)))
            else:
                encoded = align(writer.elements(frame, metadata[index] if metadata else None, bed=bed))
            if encoded != bytes.fromhex(payload):
                raise ValueError(f"{name} AU {index}: spectral payload differs")
            total += 1
    for name, plan in PLANS.items():
        writer = Writer(tables)
        entries = getattr(hoa_vectors, name)
        if len(entries) != plan.aus:
            raise ValueError(f"{name}: expected {plan.aus} AUs, got {len(entries)}")
        for index, (payload, plain, frame) in enumerate(entries):
            if tuple(c.fdp for c in frame.channels) != tuple(grid[index] for grid in plan.indices):
                raise ValueError(f"{name} AU {index}: FDP spacing indices differ from the plan")
            # Preserve only the HOA metadata. The HOA decoder test checks it
            # against the authored routing, direction and prediction model.
            metadata = hoa_metadata(bytes.fromhex(payload))
            if (align(writer.elements(frame)) != bytes.fromhex(plain) or
                    align(writer.elements(frame, metadata, bed=False)) != bytes.fromhex(payload)):
                raise ValueError(f"{name} AU {index}: spectral payload differs")
            total += 2
    print(f"{total} MPEG-H FD access units reproduced byte for byte")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, nargs="?", help="also check against a pinned libxaac source tree")
    args = parser.parse_args()
    tables = Tables()
    if args.source:
        check_source(args.source, tables)
    check(tables)
