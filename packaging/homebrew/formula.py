# SPDX-License-Identifier: Apache-2.0
"""Render Formula/libooa.rb using the Full SDK pins from this release checkout."""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
from string import Template
import subprocess
import sys
import tarfile
from urllib.parse import urlsplit


def project_version(archive):
    with tarfile.open(archive, "r:gz") as source:
        for member in source:
            path = PurePosixPath(member.name)
            if member.isfile() and path.name == "CMakeLists.txt" and len(path.parts) <= 2:
                cmake = source.extractfile(member).read().decode()
                match = re.search(r"^project\(OpenObjectAudio\s+VERSION\s+(\d+\.\d+\.\d+)\b", cmake, re.MULTILINE)
                if match:
                    return match[1]
    raise SystemExit("Expected an OpenObjectAudio source archive containing the top-level CMakeLists.txt")


def full_materials(directories):
    # Read the trusted checkout's pins without executing the input archive.
    sdk = Path(__file__).resolve().parents[2] / "tools/build_sdk.py"
    command = [sys.executable, "-B", sdk, "materials", "--config", "full"]
    for directory in directories:
        command.extend(["--check", directory])
    result = subprocess.run(command, stdout=subprocess.PIPE)
    if result.returncode in (3, 4):
        missing = [row["name"] for row in json.loads(result.stdout) if not row["present"]]
        raise SystemExit(f"Missing or incorrect Full SDK archives: {', '.join(missing)}")
    result.check_returncode()
    return json.loads(result.stdout)


def ruby_string(value):
    return json.dumps(value, ensure_ascii=False).replace("#", r"\#")


def resource(row):
    name = ruby_string(row["name"])
    if "git" in row and not row.get("present"):
        git = row["git"]
        spec = f'url {ruby_string(git["url"])}, revision: {ruby_string(git["commit"])}'
        if git["paths"]:
            path, = git["paths"]
            spec += f", only_path: {ruby_string(path)}"
    else:
        url = Path(row["present"]).as_uri() if row.get("present") else row["url"]
        spec = f'url {ruby_string(url)}\n    sha256 {ruby_string(row["sha256"])}'
    return f"  resource {name} do\n    {spec}\n  end"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="source .tar.gz, optionally with one enclosing directory")
    parser.add_argument("--url", help="HTTPS URL of that same archive (default: local file URI)")
    parser.add_argument("--materials", type=Path, action="append", default=[],
                        help="use verified local archives for all resources (repeatable; default: pinned upstreams)")
    args = parser.parse_args()
    if args.url is not None:
        parsed = urlsplit(args.url)
        if parsed.scheme != "https" or not parsed.hostname or parsed.username is not None:
            parser.error("--url requires an HTTPS download URL without credentials")
        if args.materials:
            parser.error("--materials is for local formulae only, omit --url")
    url = args.url or args.archive.resolve().as_uri()
    pins = full_materials(args.materials)
    # A verified local response replaces its build-time measurement source.
    downloads = [pin["measurement_source"] if "generator" in pin and not pin.get("present") else pin
                 for pin in pins]
    template = Template(Path(__file__).with_name("libooa.rb.in").read_text())
    print(template.substitute(url=ruby_string(url), version=project_version(args.archive),
                              sha256=hashlib.sha256(args.archive.read_bytes()).hexdigest(),
                              resources="\n\n".join(map(resource, downloads))), end="")


if __name__ == "__main__":
    main()
