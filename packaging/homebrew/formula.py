# SPDX-License-Identifier: Apache-2.0
"""Render Formula/libooa.rb for the exact source archive that Homebrew will fetch."""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
from string import Template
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="source .tar.gz, optionally with one enclosing directory")
    parser.add_argument("--url", help="HTTPS URL of that same archive (default: local file URI)")
    args = parser.parse_args()
    if args.url is not None:
        parsed = urlsplit(args.url)
        if parsed.scheme != "https" or not parsed.hostname or parsed.username is not None:
            parser.error("--url requires an HTTPS download URL without credentials")
    url = args.url or args.archive.resolve().as_uri()
    template = Template(Path(__file__).with_name("libooa.rb.in").read_text())
    print(template.substitute(url=json.dumps(url, ensure_ascii=False).replace("#", r"\#"),
                              version=project_version(args.archive),
                              sha256=hashlib.sha256(args.archive.read_bytes()).hexdigest()), end="")


if __name__ == "__main__":
    main()
