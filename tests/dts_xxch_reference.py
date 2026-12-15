#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Identify JOINX96 numbering from three offline decodes by the same decoder."""
import argparse
import json
import math
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from verify_audio import FloatWave, WaveError, floats, sha256  # noqa: E402

# Keep the two independently coded sources distinguishable even when
# a decoder exports WAVE files without retaining input identifiers.
INPUTS = {
    "join": "4c7c55c462010e2a8141664e2f2724abec1e863e04bf07cd01d95bf9c78e1b46",
    "lsr": "17b54c1439afdf8411de11241424368474fa755b8cc9117ad9c05ff32c371666",
    "rss": "d4320ca358aa3e8334f240ac91c540b92dc74472300dd4d692d9002bdda7246e",
}


def compare(root: Path) -> dict:
    # All three inputs have the same 7.1 low band. The two controls
    # differ only in the high-band pulse independently coded on Rsr.
    pcm, hashes = {}, {}
    for case, expected in INPUTS.items():
        path = root / f"xxch-{case}.wav"
        source = path.with_suffix(".dts")
        hashes[source.name] = sha256(source)
        if hashes[source.name] != expected:
            raise WaveError(f"{source.name}: unexpected coded input")
        with FloatWave(path) as wav:
            if (wav.sample_rate, wav.channels, wav.channel_mask, wav.frames) != (96000, 8, 0x63f, 3072):
                raise WaveError(f"{path.name}: expected 3072 frames of 96 kHz WAVE 7.1 (mask 0x63f)")
            pcm[case] = floats(wav.read(wav.frames))
            if not all(map(math.isfinite, pcm[case])):
                raise WaveError(f"{path.name}: non-finite sample")
        hashes[path.name] = sha256(path)
    delta = [sum(x != y for x, y in zip(pcm["lsr"][ch::8], pcm["rss"][ch::8])) for ch in range(8)]
    if [ch for ch, count in enumerate(delta) if count] != [5]:
        raise WaveError(f"controls must differ on rear right only, differing samples by channel: {delta}")
    match = next((role for role in ("lsr", "rss") if pcm["join"] == pcm[role]), None)
    return {"sha256": hashes, "different_rear_right_samples": delta[5], "joinx96_1_matches": match}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="xxch-{join,lsr,rss}.dts and corresponding WAVE exports")
    parser.add_argument("--decoder", required=True, help="decoder name and version used for all three exports")
    args = parser.parse_args()
    try:
        result = compare(args.directory)
    except (WaveError, OSError) as exc:
        parser.error(str(exc))
    print(json.dumps({"reported_decoder": args.decoder, **result}, indent=2))
    sys.exit(0 if result["joinx96_1_matches"] else 1)
