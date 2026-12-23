# SPDX-License-Identifier: Apache-2.0
"""Compare native base PCM to the external FFmpeg 9.1 encoder and decoder.

python3 -B tests/eac3_reference.py build/ooa_eac3_pcm_dump --ffmpeg ffmpeg --report errors.json
"""
import argparse
from array import array
import hashlib
from itertools import combinations
import json
import math
from operator import mul
from pathlib import Path
import subprocess
import sys
import tempfile


AU = 1536
UNITS = 5
CPL_START_BAND = 2
FLOAT = "f32le" if sys.byteorder == "little" else "f32be"
ROLES = {
    "mono": "FC", "stereo": "FL FR", "3.0": "FL FR FC", "3.0(back)": "FL FR BC",
    "quad(side)": "FL FR SL SR", "4.0": "FL FR FC BC", "5.1(side)": "FL FR FC LFE SL SR",
}
FREQUENCY = dict(FL=337, FR=631, FC=431, BC=829, LFE=67, SL=947, SR=1051)


def cases():
    for codec in ("ac3", "eac3"):
        for rate in (32000, 44100, 48000):
            for layout, kbps, coupled in (("mono", 64, False), ("stereo", 96, True), ("stereo", 448, False),
                                          ("5.1(side)", 256, True), ("5.1(side)", 640, False)):
                yield codec, rate, layout, kbps, coupled, 6, None
            # Budget sufficient to code the coupled spectrum without shared zero-bit noise.
            for layout in ("stereo", "5.1(side)"):
                yield codec, rate, layout, 640, True, 6, 8000
        # The remaining non-dual-mono acmod values.
        for layout in ("3.0", "3.0(back)", "4.0", "quad(side)"):
            yield codec, 48000, layout, 320, True, 6, None
    # Several syncframes share each six-block access unit.
    for kbps, blocks in ((1500, 3), (3072, 2), (6140, 1)):
        yield "eac3", 48000, "5.1(side)", kbps, False, blocks, None


def signal(rate, roles):
    # Distinct fundamentals and a shared swept component with changing polarity.
    # Offset impulses near the AU boundaries exercise the window overlap.
    pcm = array("f")
    for i in range(UNITS * AU - 256):  # FFmpeg adds 256 samples of encoder delay.
        t = i / rate
        sweep = .06 * math.sin(math.tau * rate * (.1 + .22 * i / (UNITS * AU)) * t)
        for c, role in enumerate(roles):
            x = .19 * math.sin(math.tau * FREQUENCY[role] * t)
            if role != "LFE":
                x += -sweep if c % 2 and (i // AU) % 2 else sweep
                if (i + 37 * c) % AU == AU - 19:
                    x += .48
            pcm.append(x)
    return pcm.tobytes()


def kbd():
    # Direct KBD(5) window from the series for I0, independent of the synthesis FFT.
    rise = []
    total = 0.0
    for i in range(256):
        q = (2.5 * math.pi)**2 * (1 - (i / 128 - 1)**2)
        term = 1.0
        for k in range(1, 40):
            total += term
            term *= q / k**2
        rise.append(total)
    return [math.sqrt(v / (total + 1)) for v in rise]


WINDOW = kbd()
DCT = [[math.cos(math.pi / 256 * (n + .5) * (k + .5)) / 128 for n in range(256)] for k in range(256)]
dot = getattr(math, "sumprod", lambda a, b: sum(map(mul, a, b)))


def mdct(x):
    # The encoder emits long blocks. A complete overlapped pair recovers one
    # spectrum. The last half-window has no successor and is tested in PCM only.
    x = list(x)
    w = WINDOW
    result = []
    for o in range(0, len(x) - 256, 256):
        folded = [w[128 + i] * x[o + 383 - i] + w[127 - i] * x[o + 384 + i] for i in range(128)]
        folded.extend(w[255 - i] * x[o + 255 - i] - w[i] * x[o + i] for i in range(128))
        result.extend(dot(row, folded) for row in DCT)
    return result


def compare_dither(pcm, ref, alternate):
    # FFmpeg shares a coupling noise value. OOA draws one per destination.
    # Find stable coefficients from the external decoder alone by varying
    # its noise sequence, then check them against OOA without phase fitting.
    actual = mdct(pcm)
    original = mdct(ref)
    others = [mdct(alt) for alt in alternate]
    stable, noise = [], {}
    for i, (y, *variants) in enumerate(zip(original, *others)):
        spread = max(abs(v - y) for v in variants)
        if spread <= 1e-8:
            stable.append(abs(actual[i] - y))
        # Use only clearly varying bins above the coupling start (TS 102 366 §6.4).
        if spread > 1e-7 and i % 256 >= 37 + 12 * CPL_START_BAND:
            noise[i] = actual[i]
    if not stable or not noise:
        raise AssertionError("reference did not isolate stable and noise-varying coefficients")
    ref_energy = sum(sum(row[i]**2 for i in noise) for row in [original, *others]) / (1 + len(others))
    ratio = math.sqrt(sum(v**2 for v in noise.values()) / ref_energy)
    return {"stable_bins": len(stable), "stable_max_abs": max(stable), "noise_rms_ratio": ratio}, noise


def sign_checks(noise):
    # TS 102 366 §6.3.4 calls for uncorrelated dither after separation.
    # Compare signs so unequal coupling gains do not weight the statistic.
    pairs = {}
    for a, b in combinations(noise, 2):
        bins = noise[a].keys() & noise[b].keys()
        if not bins:
            raise AssertionError(f"no common dither bins for {a}/{b}")
        score = sum(1 if (noise[a][i] < 0) == (noise[b][i] < 0) else -1 for i in bins)
        # The sum of N independent fair signs has standard deviation sqrt(N).
        pairs[f"{a}/{b}"] = {"bins": len(bins), "sign_product_mean": score / len(bins),
                             "passed": abs(score) <= 5 * math.sqrt(len(bins))}
    return pairs


def metrics(actual, expected, roles, alternate):
    if len(actual) != len(expected) or len(actual) != UNITS * AU * len(roles):
        raise AssertionError(f"scalar samples: native {len(actual)}, reference {len(expected)}")
    result, noise = {}, {}
    for c, role in enumerate(roles):
        pcm, ref = actual[c::len(roles)], expected[c::len(roles)]
        errors = [abs(x - y) for x, y in zip(pcm, ref)]
        if not all(map(math.isfinite, errors)) or not any(ref) or not any(pcm):
            raise AssertionError(f"non-finite or silent channel {role}")
        peak = max(errors)
        rms = math.sqrt(dot(errors, errors) / len(errors))
        stats = {"max_abs": peak, "peak_sample": errors.index(peak),
                 "rms": rms, "after_first_au_max_abs": max(errors[AU:])}
        if alternate and role != "LFE":
            spectral, noise[role] = compare_dither(pcm, ref, [alt[c::len(roles)] for alt in alternate])
            stats.update(spectral)
            level_db = 10 * math.log10(dot(pcm, pcm) / dot(ref, ref))
            relative = rms / math.sqrt(dot(ref, ref) / len(ref))
            stats.update(level_db=level_db, relative_rms=relative)
            # At least 30 dB signal-to-error, 0.01 dB level agreement, and
            # coupled-band noise within 6 dB of the reference realizations.
            stats["passed"] = (peak <= .0625 and relative <= 10**(-30 / 20) and abs(level_db) <= .01
                               and stats["stable_max_abs"] <= 1e-6 and .5 <= stats["noise_rms_ratio"] <= 2)
        else:
            stats["passed"] = peak <= 1e-6 and rms <= 1e-7
        result[role] = stats
    return result, sign_checks(noise)


def compare(tool, ffmpeg, case, work):
    codec, rate, layout, kbps, coupled, blocks, cutoff = case
    roles = ROLES[layout].split()
    enc = ["-f", FLOAT, "-ar", str(rate), "-channel_layout", layout, "-i", "pipe:0",
           "-c:a", codec, "-b:a", f"{kbps}k", "-channel_coupling", str(int(coupled))]
    if coupled:
        enc.extend(["-cpl_start_band", str(CPL_START_BAND)])
    if cutoff:
        enc.extend(["-cutoff", str(cutoff)])
    stream = subprocess.check_output([*ffmpeg, *enc, "-f", codec, "pipe:1"], input=signal(rate, roles))

    def reference(data, consistent):
        decoded = subprocess.check_output(
            [*ffmpeg, "-f", codec, "-cons_noisegen", str(consistent), "-drc_scale", "0",
             "-err_detect", "explode", "-i", "pipe:0", "-f", FLOAT, "pipe:1"], input=data)
        return array("f", decoded)

    expected = reference(stream, 1)
    alternate = []
    if coupled and not cutoff:
        # One continuous noise generator across three copies of the same
        # coded spectra. Overlap from the previous copy cancels in the MDCT.
        variants = reference(stream * 3, 0)
        n = len(expected)
        if len(variants) != 3 * n:
            raise AssertionError("incomplete external dither reference")
        alternate = [variants[i:i + n] for i in range(0, 3 * n, n)]

    src, dst = work / f"signal.{codec}", work / "decoded.f32"
    src.write_bytes(stream)

    def native():
        result = subprocess.run([tool, src, dst], capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(f"decoder exited {result.returncode}: {result.stderr.strip()}")
        info = [row.split() for row in result.stdout.splitlines()]
        if info != [[str(rate), str(blocks * 256), *roles]] * (UNITS * 6 // blocks):
            raise AssertionError(f"unexpected frame count, block size, rate or speakers: {info}")
        return dst.read_bytes()

    pcm = native()
    if alternate and native() != pcm:
        raise AssertionError("inconsistent PCM after restarting the decoder")
    channels, pairs = metrics(array("f", pcm), expected, roles, alternate)
    return {"bitstream_sha256": hashlib.sha256(stream).hexdigest(), "channels": channels, "dither_pairs": pairs}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    ffmpeg = [args.ffmpeg, "-nostdin", "-v", "error", "-xerror", "-cpuflags", "0"]
    version = subprocess.check_output([args.ffmpeg, "-version"], text=True).splitlines()[0]
    rows = []
    failures = 0
    with tempfile.TemporaryDirectory() as directory:
        for case in cases():
            codec, rate, layout, kbps, coupled, blocks, cutoff = case
            row = {"codec": codec, "rate": rate, "layout": layout, "kbps": kbps,
                   "coupling": coupled, "blocks_per_frame": blocks, "cutoff_hz": cutoff}
            rows.append(row)
            try:
                row.update(compare(args.tool.resolve(), ffmpeg, case, Path(directory)))
                peak = max(x["max_abs"] for x in row["channels"].values())
                rms = max(x["rms"] for x in row["channels"].values())
                row["passed"] = all(x["passed"] for group in ("channels", "dither_pairs") for x in row[group].values())
                verdict = "pass" if row["passed"] else "FAIL"
                mode = "spectral+dither" if row["dither_pairs"] else "sample"
                print(f"{verdict} {mode} {case} peak={peak:.3g} worst channel RMS={rms:.3g}")
            except (AssertionError, subprocess.CalledProcessError) as error:
                row.update(passed=False, error=str(error))
                print(f"{case} {error}", file=sys.stderr)
            failures += not row["passed"]
    if args.report:
        args.report.write_text(json.dumps({"ffmpeg": version, "access_units_per_case": UNITS, "cases": rows},
                                          indent=2) + "\n", encoding="utf-8")
    print(f"{len(rows) - failures}/{len(rows)} passed")
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
