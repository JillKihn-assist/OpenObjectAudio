#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check Release paths and the separation of test-only codec references from the SDK."""
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import sdk_package  # noqa: E402


def main(build_report, package_report, verify_report):
    package = json.loads(package_report.read_bytes())
    verified = json.loads(verify_report.read_bytes())
    print(package["archive"]["name"], package["archive"]["size"], "bytes,", len(package["licenses"]), "license files")
    errors = []
    for stage, report in (("package", package), ("verify-package", verified)):
        for leak in report["build_paths_in_binaries"]:
            errors.append(f"{stage}: {leak['file']} ({', '.join(leak['roots'])})")

    dependencies = package["dependencies"]
    if ("ffmpeg" in package["materials"] or "FFmpeg" in dependencies
            or "FFmpeg" in dependencies.get("OpenObjectAudioIO", {})):
        sys.exit("Found the test-only FFmpeg dependency in the Release SDK")

    # Opt-in comparison builds still check the reference archives themselves.
    build = json.loads(build_report.read_bytes())
    needles = sdk_package.forbidden_roots({"cache": [build["paths"]["cache"]]})
    libraries = {}
    for component in build["components"]:
        if component["component"] != "opus-reference":
            continue
        prefix = Path(component["prefix"])
        backend = prefix / "ooa-backend.json"
        for name in json.loads(backend.read_bytes())["sha256"]:
            if name.endswith((".a", ".lib")):
                libraries[f"{component['component']}/{name}"] = prefix / "lib" / name
    for leaks in sdk_package.scan(libraries, needles):
        errors.extend(f"{leak['file']} (cache)" for leak in leaks)
    if errors:
        sys.exit("Build paths in Release binaries:\n" + "\n".join(errors))


if __name__ == "__main__":
    main(*map(Path, sys.argv[1:]))
