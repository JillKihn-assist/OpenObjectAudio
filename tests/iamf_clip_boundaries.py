#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Two checks of libiamf conformance vectors at the edges of their valid range.

Lossless 5.1 references. iamf-tools writes its 5.1 references with channel mask 0x3F,
which names the +-110 degree pair as back speakers; the CLI names it surround_left and
surround_right (IAMF 3.6.1, BS.2051 system B), so these cases cannot go through
tools/verify_audio.py, which keeps rear and surround apart. Here each render must have
the reference's channels and length, stay within the tolerance of the other LPCM cases
(max 6.2e-5, RMS 3e-5), fit worse when shifted by one sample either way, and every
output channel must fit its own reference channel better than any other.

Re-wrapping. The script re-wraps libiamf conformance vectors (tests/corpus/iamf-conformance.json, IA
sequences encoded by iamf-tools) in ISO base media files that this script writes
itself, and renders them with the installed CLI. The vectors cover scalable channel
elements and presentations that mix channel, scalable and scene elements, with
temporal units of 64, 512, 960, 1024 and 2880 samples and trims at the start or the
end of the sequence. iamf-tools puts all samples of its fragmented files into one
'moof'; here the same samples go into a plain file and into fragmented files whose
fragments end after every sample, after every seventh sample, before the last unit
only, and at irregular places. Every sample is one temporal unit without temporal
delimiters (IAMF 6.2.2), its duration counts the samples up to the end trim and its
decode time is the unit's first sample; the single edit starts at the start trim and
lasts the valid samples; a version 2 'roll' group description gives every sample
the codec's audio_roll_distance. Each file must render to the same WAVE file as the
raw sequence, byte for byte, with the same unit timeline, no timeline mismatch, a
consistent edit and the codec's roll distance. Self-consistency only: the container
is self-authored, the bitstream is not."""

import argparse
import json
import math
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from verify_audio import FloatWave, floats  # noqa: E402

# Raw sequence, presentation, target. Scalable: 000036 (LPCM, 512, stereo + 5.1),
# 000226 (LPCM, 1024, 5.1.2 + 7.1.4 with demixing and recon gain), 000049 (Opus, 2880,
# stereo + 5.1). Mixed: 000086 (LPCM, 64, first-order Ambisonics + 3.1.2/5.1.2),
# 000402 (LPCM, 1024, 5.1 + stereo), 000087 (Opus, 960, stereo/5.1 + stereo),
# 000123 (Opus, 960, 7.1.4 + third-order Ambisonics; binaural adds the filter tail).
CASES = [
    ("test_000036.iamf", 42, "5.1"),
    ("test_000226.iamf", 42, "7.1.4"),
    ("test_000049.iamf", 42, "5.1"),
    ("test_000086.iamf", 42, "2.0"),
    ("test_000402.iamf", 42, "5.1"),
    ("test_000087.iamf", 42, "5.1"),
    ("test_000123.iamf", 42, "binaural"),
]
# Input, presentation, target, reference (iamf-tools, 16-bit). 000036 is a 512-sample
# scalable element (stereo + 5.1) trimmed at the end; 000402 mixes a 5.1 and a stereo
# element in 1024-sample units, trimmed at the end.
REFERENCES = [
    ("test_000036.iamf", 42, "5.1", "test_000036_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000036_s.mp4", 42, "5.1", "test_000036_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000036_f.mp4", 42, "5.1", "test_000036_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000402.iamf", 42, "5.1", "test_000402_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000402_s.mp4", 42, "5.1", "test_000402_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000402_f.mp4", 42, "5.1", "test_000402_rendered_id_42_sub_mix_0_layout_1.wav"),
]
MAX_ABS, RMS = 6.2e-5, 3e-5
TIMELINE = ("unit", "start_sample", "sample_count", "codec_valid", "written")
TIMESCALE = 48000


def u8(v):
    return struct.pack(">B", v)


def u16(v):
    return struct.pack(">H", v)


def u32(v):
    return struct.pack(">I", v)


def u64(v):
    return struct.pack(">Q", v)


def box(kind, body):
    return u32(8 + len(body)) + kind + body


def full(kind, version, flags, body):
    return box(kind, u32(version << 24 | flags) + body)


def leb128(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        out.append(byte | (0x80 if value else 0))
        if not value:
            return bytes(out)


def sample_entry(descriptors):
    iacb = box(b"iacb", u8(1) + leb128(len(descriptors)) + descriptors)
    # SampleEntry and AudioSampleEntry fields: channelcount and samplerate 0 for IAMF.
    body = bytes(6) + u16(1) + bytes(8) + u16(0) + u16(16) + u16(0) + u16(0) + u32(0) + iacb
    return box(b"iamf", body)


def roll_group(distance):
    # Version 2: default_group_description_index 1 applies to every unmapped sample.
    return full(b"sgpd", 2, 0, b"roll" + u32(2) + u32(1) + u32(1) + u16(distance & 0xFFFF))


def moov(descriptors, samples, roll, edit, *, fragmented, offsets=()):
    durations = [d for _, d, _ in samples]
    total = sum(durations)
    mvhd = full(b"mvhd", 0, 0, u32(0) + u32(0) + u32(TIMESCALE) + u32(0 if fragmented else total) + u32(0x00010000)
                + u16(0x0100) + bytes(10) + u32(0x00010000) + bytes(12) + u32(0x00010000) + bytes(12)
                + u32(0x40000000) + bytes(24) + u32(2))
    tkhd = full(b"tkhd", 0, 7, u32(0) + u32(0) + u32(1) + u32(0) + u32(0 if fragmented else total) + bytes(8)
                + u16(0) + u16(0) + u16(0x0100) + u16(0) + u32(0x00010000) + bytes(12) + u32(0x00010000) + bytes(12)
                + u32(0x40000000) + u32(0) + u32(0))
    elst = full(b"elst", 0, 0, u32(1) + u32(edit[0]) + u32(edit[1]) + u16(1) + u16(0))
    mdhd = full(b"mdhd", 0, 0, u32(0) + u32(0) + u32(TIMESCALE) + u32(0 if fragmented else total) + u16(0x55C4) + u16(0))
    hdlr = full(b"hdlr", 0, 0, bytes(4) + b"soun" + bytes(12) + b"\0")
    stsd = full(b"stsd", 0, 0, u32(1) + sample_entry(descriptors))
    if fragmented:
        tables = (full(b"stts", 0, 0, u32(0)) + full(b"stsc", 0, 0, u32(0)) + full(b"stsz", 0, 0, u32(0) + u32(0))
                  + full(b"stco", 0, 0, u32(0)))
    else:
        runs = []
        for d in durations:
            if runs and runs[-1][1] == d:
                runs[-1][0] += 1
            else:
                runs.append([1, d])
        tables = (full(b"stts", 0, 0, u32(len(runs)) + b"".join(u32(n) + u32(d) for n, d in runs))
                  + full(b"stsc", 0, 0, u32(1) + u32(1) + u32(1) + u32(1))
                  + full(b"stsz", 0, 0, u32(0) + u32(len(samples)) + b"".join(u32(len(s)) for s, _, _ in samples))
                  + full(b"stco", 0, 0, u32(len(offsets)) + b"".join(u32(o) for o in offsets)))
    stbl = box(b"stbl", stsd + tables + roll_group(roll))
    dinf = box(b"dinf", full(b"dref", 0, 0, u32(1) + full(b"url ", 0, 1, b"")))
    minf = box(b"minf", full(b"smhd", 0, 0, bytes(4)) + dinf + stbl)
    trak = box(b"trak", tkhd + box(b"edts", elst) + box(b"mdia", mdhd + hdlr + minf))
    mvex = box(b"mvex", full(b"trex", 0, 0, u32(1) + u32(1) + u32(0) + u32(0) + u32(0))) if fragmented else b""
    return box(b"moov", mvhd + trak + mvex)


FTYP = box(b"ftyp", b"iso6" + u32(0) + b"iso6iamf")


def plain_file(descriptors, samples, roll, edit):
    # The moov size does not depend on the offsets' values, so measure it once.
    size = len(moov(descriptors, samples, roll, edit, fragmented=False, offsets=[0] * len(samples)))
    offsets, at = [], len(FTYP) + size + 8
    for s, _, _ in samples:
        offsets.append(at)
        at += len(s)
    head = moov(descriptors, samples, roll, edit, fragmented=False, offsets=offsets)
    return FTYP + head + box(b"mdat", b"".join(s for s, _, _ in samples))


def fragmented_file(descriptors, samples, roll, edit, sizes):
    out = FTYP + moov(descriptors, samples, roll, edit, fragmented=True)
    first, sequence = 0, 1
    for size in sizes:
        part = samples[first:first + size]
        def fragment(data_offset):
            trun = full(b"trun", 0, 0x301, u32(len(part)) + u32(data_offset)
                        + b"".join(u32(d) + u32(len(s)) for s, d, _ in part))
            traf = box(b"traf", full(b"tfhd", 0, 0x20000, u32(1)) + full(b"tfdt", 1, 0, u64(part[0][2])) + trun)
            return box(b"moof", full(b"mfhd", 0, 0, u32(sequence)) + traf)
        moof = fragment(len(fragment(0)) + 8)
        out += moof + box(b"mdat", b"".join(s for s, _, _ in part))
        first += size
        sequence += 1
    assert first == len(samples)
    return out


def layouts(n):
    """Fragment sizes: every sample, every seventh, all but the last unit, irregular."""
    irregular, total, step = [], 0, 1
    while total < n:
        irregular.append(min(step, n - total))
        total += irregular[-1]
        step = step % 5 + 1
    sevens = [7] * (n // 7) + ([n % 7] if n % 7 else [])
    last = [n - 1, 1] if n > 1 else [1]
    return {"every-sample": [1] * n, "every-7": sevens, "before-last": last, "irregular": irregular}


def cli_rows(cli, command, source, presentation, target, output):
    args = [str(cli), command, str(source), "--presentation", str(presentation)]
    if command == "render":
        args += ["--target", target, "--output", str(output), "--overwrite"]
        subprocess.run(args, check=True, stdout=subprocess.DEVNULL)
        text = Path(str(output) + ".jsonl").read_text()
    else:
        text = subprocess.run(args, check=True, capture_output=True, text=True).stdout
    return [json.loads(line) for line in text.splitlines() if line.strip()]


def split(raw, rows):
    """The descriptors and the MP4 samples (unit bytes without temporal delimiters,
    duration up to the end trim, decode time) of a raw sequence, as the CLI frames it."""
    descriptors = raw[:next(r for r in rows if r["type"] == "sequence")["descriptor_bytes"]]
    units = [r for r in rows if r["type"] == "unit"]
    bounds = [u["source_byte_offset"] for u in units] + [len(raw)]
    samples = []
    for u, begin, end in zip(units, bounds, bounds[1:]):
        data = raw[begin:end]
        while data and data[0] >> 3 == 2:  # OBU_IA_Temporal_Delimiter; obu_size is a leb128
            size_end = 1
            while data[size_end] & 0x80:
                size_end += 1
            length = 0
            for i, byte in enumerate(data[1:size_end + 1]):
                length |= (byte & 0x7F) << (7 * i)
            data = data[size_end + 1 + length:]
        valid_end = u["codec_valid"]["end"]
        samples.append((data, u["sample_count"] if valid_end is None else valid_end, u["start_sample"]))
    first_valid = next(i for i, u in enumerate(units) if u["codec_valid"]["end"] != 0)
    start_trim = units[first_valid]["start_sample"] + (units[first_valid]["codec_valid"]["begin"] or 0)
    valid = sum(len_ for len_ in (
        (u["codec_valid"]["end"] if u["codec_valid"]["end"] is not None else u["sample_count"])
        - (u["codec_valid"]["begin"] or 0) for u in units) if len_ > 0)
    return descriptors, samples, (valid, start_trim)


def channels_of(path):
    with FloatWave(path) as wave:
        values = floats(wave.read(wave.frames))
        return [values[c::wave.channels] for c in range(wave.channels)]


def rms(a, b, lag=0):
    n = len(b)
    pairs = range(max(0, -lag), min(n, n - lag))
    return math.sqrt(sum((a[i + lag] - b[i]) ** 2 for i in pairs) / max(1, len(pairs)))


def check_reference(cli, corpus, work, source, presentation, target, reference):
    output = work / f"{source}-{presentation}-{target}.wav"
    cli_rows(cli, "render", corpus / source, presentation, target, output)
    ours, theirs = channels_of(output), channels_of(corpus / reference)
    if len(ours) != len(theirs) or len(ours[0]) != len(theirs[0]):
        print(f"{source} | {target} | {len(ours)} x {len(ours[0])} vs {len(theirs)} x {len(theirs[0])}")
        return False
    peak = max(max(abs(x - y) for x, y in zip(a, b)) for a, b in zip(ours, theirs))
    total = math.sqrt(sum(rms(a, b) ** 2 for a, b in zip(ours, theirs)) / len(ours))
    shifted = [math.sqrt(sum(rms(a, b, lag) ** 2 for a, b in zip(ours, theirs)) / len(ours)) for lag in (-1, 1)]
    # Each output channel against every reference channel: its own must fit best.
    order = [min(range(len(theirs)), key=lambda r: rms(a, theirs[r])) for a in ours]
    print(f"{source} | {reference} | {target} | {len(ours)} x {len(ours[0])} | {peak:.3g} | {total:.3g} | "
          f"{shifted[0]:.3g} / {shifted[1]:.3g} | {order}")
    return (peak <= MAX_ABS and total <= RMS and all(v > total for v in shifted)
            and order == list(range(len(ours))))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--corpus", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args(argv)
    args.work.mkdir(parents=True, exist_ok=True)
    failures = []
    print("input | reference | target | channels x samples | max abs error | rms error | shifted -1 / +1 | "
          "best reference channel of each output channel")
    for source, presentation, target, reference in REFERENCES:
        if not check_reference(args.cli, args.corpus, args.work, source, presentation, target, reference):
            failures.append(f"{source} against {reference}")
    print("raw | presentation | target | units | samples per unit | file | wave bytes equal | timeline equal | "
          "timeline mismatches | edit consistent | roll distance")
    for raw_name, presentation, target in CASES:
        raw = (args.corpus / raw_name).read_bytes()
        reference = args.work / f"{raw_name}-{presentation}-{target}.wav"
        raw_rows = cli_rows(args.cli, "render", args.corpus / raw_name, presentation, target, reference)
        roll = next(r for r in raw_rows if r["type"] == "codec_config")["roll_distance"]
        descriptors, samples, (valid, start_trim) = split(raw, raw_rows)
        edit = (valid, start_trim)
        files = {"plain": plain_file(descriptors, samples, roll, edit)}
        for name, sizes in layouts(len(samples)).items():
            files[f"fragments-{name}"] = fragmented_file(descriptors, samples, roll, edit, sizes)
        raw_units = [r for r in raw_rows if r["type"] == "unit"]
        for name, data in files.items():
            mp4 = args.work / f"{raw_name}-{name}.mp4"
            mp4.write_bytes(data)
            wave = args.work / f"{raw_name}-{name}-{presentation}-{target}.wav"
            rows = cli_rows(args.cli, "render", mp4, presentation, target, wave)
            units = [r for r in rows if r["type"] == "unit"]
            same_wave = wave.read_bytes() == reference.read_bytes()
            same_timeline = len(units) == len(raw_units) and all(
                all(x[k] == y[k] for k in TIMELINE) for x, y in zip(raw_units, units))
            container = next(r for r in rows if r["type"] == "container")
            end = next(r for r in rows if r["type"] == "end")["container"]
            print(f"{raw_name} | {presentation} | {target} | {len(units)} | {raw_units[0]['sample_count']} | {name} | "
                  f"{same_wave} | {same_timeline} | {end['timeline_mismatches']} | {end['edit_consistent']} | "
                  f"{container.get('roll_distance')}")
            if (not same_wave or not same_timeline or end["timeline_mismatches"] or end["edit_consistent"] is not True
                    or container.get("roll_distance") != roll or container.get("fragmented") != name.startswith("fragments")
                    or rows[0].get("format") != "iamf-mp4"):
                failures.append(f"{raw_name} {name}")
    for failure in failures:
        print(f"differs: {failure}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
