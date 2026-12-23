# SPDX-License-Identifier: Apache-2.0
"""Verify a Homebrew keg or a Debian installation from a separate CMake build."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
TESTS = HERE.parent / "tests"


def check_install(prefix, work):
    bin_dir = prefix / "bin"
    data = prefix / "share/OpenObjectAudio"
    subprocess.run(["cmake", "-S", HERE / "consumer", "-B", work, f"-Dprefix={prefix}",
                    "-DCMAKE_BUILD_TYPE=Release"], check=True)
    subprocess.run(["cmake", "--build", work, "--target", "ooa_c_capabilities", "transport"], check=True)
    caps = json.loads(subprocess.check_output([work / "examples/ooa_c_capabilities"]))
    loaded = Path(caps["library_path"]).resolve()
    manifest = json.loads((data / "licenses/manifest.json").read_text())["OpenObjectAudio"]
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
            or {k for k, v in caps["features"].items() if v} != {"truehd_decode", "dts_uhd_objects", "dts_uhd_sync"}):
        raise SystemExit(f"Unexpected core capability report: {caps}")

    tool = bin_dir / "ooa"
    reported = json.loads(subprocess.check_output([tool, "capabilities", "--library-path"]))
    if reported["features"] != caps["features"] or not Path(reported["library_path"]).samefile(loaded):
        raise SystemExit("The ooa command and installed C host loaded different capabilities or runtimes")
    source = TESTS / "c_api_room.ec3"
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
