# SPDX-License-Identifier: Apache-2.0
"""Verify a Homebrew keg or a Debian installation from a separate CMake build."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
TESTS = HERE.parent / "tests"


def check_playback(library, tool, source, work):
    sys.path.insert(0, str(TESTS))
    from python_wrapper_tests import wav_planes

    output = work / "room.wav"
    subprocess.run([tool, "render", source, "--target", "7.1.4", "-o", output], check=True)
    expected = wav_planes(output)
    if (len(expected) != 12 or any(len(plane) != 2688 for plane in expected)
            or not any(map(any, expected))):
        raise SystemExit("Invalid 7.1.4 output for the authored room signal")
    with library.open(source, layout="7.1.4") as audio:
        for start in (0, 753):
            if start:
                audio.seek(sample=start)
            pos = start
            while block := audio.read(509):
                end = pos + block.sample_count
                if (block.start_sample != pos or end <= pos or len(block.planes) != len(expected)
                        or any(got != ref[pos:end] for got, ref in zip(block.planes, expected))):
                    raise SystemExit(f"File cursor differs from CLI at sample {pos}")
                pos = end
            if pos != len(expected[0]):
                raise SystemExit(f"Unexpected end of file at sample {pos}")


def check_native_tables(data, receipts):
    etsi = HERE.parent / "third_party/etsi"
    aht = json.loads((etsi / "eac3-aht-pinned.json").read_bytes())
    dts = json.loads((etsi / "dts-pinned.json").read_bytes())
    core = receipts["dts-core"]
    if (receipts["EAC3"] != "native" or "FFmpeg" in receipts or receipts["eac3-aht"] != aht
            or any(core[key] != dts[key] for key in ("standard", "source_url", "notice", "pdf_sha256", "vq"))
            or core["output_sha256"] != {"ooa_dts_tables.hpp": dts["header_sha256"],
                                         "ooa_dts_lbr.hpp": dts["lbr_header_sha256"],
                                         "ooa_dts_vq.hpp": dts["vq"]["header_sha256"]}):
        raise SystemExit("Native AHT and DTS table receipts differ from the Full SDK inputs")
    if (data / "licenses/etsi/NOTICE.md").read_bytes() != (etsi / "NOTICE.md").read_bytes():
        raise SystemExit("Installed ETSI notices differ from the SDK sources")
    if json.loads((data / "cli-licenses/ffmpeg.json").read_bytes()) != receipts["OpenObjectAudioIO"]["FFmpeg"]:
        raise SystemExit("CLI and file library use different FFmpeg builds")


def check_native_dts(library, tool, work):
    from measure_dts_vq import high_band, pulse

    # Exercise both measured codebooks with a predictor and a high-band index.
    source = work / "vectors.dts"
    raw = pulse(0, 7, 0) + high_band(10) + pulse(0)
    source.write_bytes(raw)
    output = work / "vectors.f32le"
    result = json.loads(subprocess.check_output([tool, "streams", "decode", "dts", source, output]))
    pcm = bytearray()
    with library.dts_reader(presentation="native_auto_v1") as reader:
        for frame in reader.decode([raw]):
            with frame:
                mono, = frame.copy().planes
                pcm.extend(struct.pack(f"<{len(mono)}f", *mono))
    if (result["channels"] != 1 or result["sample_rate"] != 48000 or result["frames"] != 3072
            or len(pcm) != 3072 * 4 or not any(pcm) or pcm != output.read_bytes()):
        raise SystemExit("Default CLI and native Python DTS decoders disagree on the authored vectors")


def check_install(prefix, work):
    sys.path.insert(0, str(HERE.parent / "tools"))
    from build_sdk import CONFIG_FEATURES

    bin_dir = prefix / "bin"
    data = prefix / "share/OpenObjectAudio"
    subprocess.run(["cmake", "-S", HERE / "consumer", "-B", work, f"-Dprefix={prefix}",
                    "-DCMAKE_BUILD_TYPE=Release"], check=True)
    subprocess.run(["cmake", "--build", work, "--target", "ooa_c_capabilities", "transport", "file_io"], check=True)
    caps = json.loads(subprocess.check_output([work / "examples/ooa_c_capabilities"]))
    loaded = Path(caps["library_path"]).resolve()
    receipts = json.loads((data / "licenses/manifest.json").read_text())
    check_native_tables(data, receipts)
    manifest = receipts["OpenObjectAudio"]
    io = receipts["OpenObjectAudioIO"]
    if hashlib.sha256((loaded.parent / io["file"]).read_bytes()).hexdigest() != io["sha256"]:
        raise SystemExit("File I/O library differs from the installed manifest")
    if not loaded.is_relative_to(prefix) or hashlib.sha256(loaded.read_bytes()).hexdigest() != manifest["sha256"]:
        raise SystemExit(f"Loaded library disagrees with the installed manifest: {loaded}")

    # Debian registers the module with the system interpreter. Homebrew ships SDK sources.
    if sys.platform == "darwin":
        sys.path.insert(0, str(data / "python"))
    import ooa
    if not Path(ooa.__file__).samefile(data / "python/ooa/__init__.py"):
        raise SystemExit(f"Unexpected Python module: {ooa.__file__}")
    library = ooa.Library.from_prefix(prefix)
    if not library.path.samefile(loaded):
        raise SystemExit(f"Python and CMake loaded different libraries: {library.path}, {loaded}")
    if (library.version != manifest["version"] or library.version != caps["library_version"]
            or list(library.abi) != caps["library_abi"] or caps["library_abi"] != caps["header_abi"]
            or library.capabilities() != caps["features"]
            or {k for k, v in caps["features"].items() if v} != set(CONFIG_FEATURES["full"])
            or library.io_abi != (1, 1)):
        raise SystemExit(f"Unexpected Full capability report: {caps}")

    tool = bin_dir / "ooa"
    reported = json.loads(subprocess.check_output([tool, "capabilities", "--library-path"]))
    if reported["features"] != caps["features"] or not Path(reported["library_path"]).samefile(loaded):
        raise SystemExit("The ooa command and installed C host loaded different capabilities or runtimes")
    native = library.capability_report()
    for key in ("dts_native_auto", "dts_native_auto_clone", "dts_native_vq", "dts_native_hra", "dts_native_express"):
        if not (native[key] and reported[key]):
            raise SystemExit(f"Missing native DTS capability: {key}")
    if not (caps["dts_native_auto"] and caps["dts_native_auto_clone"]):
        raise SystemExit("C host could not query native automatic DTS decoding and cloning")
    check_native_dts(library, tool, work)
    source = TESTS / "c_api_room.ec3"
    subprocess.run([work / "file_io", source, "1"], check=True)
    check_playback(library, tool, source, work)
    subprocess.run([work / "transport", TESTS / "c_api_mono.ac3", source], check=True)
    subprocess.run([sys.executable, "-B", TESTS / "truehd_probe.py", tool, "--via-ooa"], check=True)
    carrier = work / "capture.iec"
    packed = json.loads(subprocess.check_output([tool, "pack", "eac3", source, carrier]))
    report = json.loads(subprocess.check_output([tool, "hdmi", "--inspect", carrier]))
    if (report["input"]["source_rate_hz"] != 48000 or report["input"]["source_channels"] != 5
            or report["input"]["periods"] != packed["bursts"] or packed["bytes"] != carrier.stat().st_size):
        raise SystemExit(f"Unexpected E-AC-3 carrier: {packed} / {report}")
    print(f"Verified {loaded} ({manifest['sha256']}) and {packed['bursts']} E-AC-3 bursts")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path)
    with tempfile.TemporaryDirectory() as directory:
        check_install(parser.parse_args().prefix.resolve(), Path(directory))
