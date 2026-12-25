#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a signed, local APT repository from one binary release of OpenObjectAudio."""
import argparse
import gzip
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


def output(*args, cwd=None):
    return subprocess.check_output(args, cwd=cwd)


def index_packages(root, suite, packages):
    recipes = Path(__file__).resolve().parents[1] / "packaging"
    version_expected = output("dpkg-parsechangelog", "-SVersion", cwd=recipes).decode().strip()
    expected = set(output("dh_listpackages", cwd=recipes).decode().split())
    pool = root / "pool/main/o/openobjectaudio"
    pool.mkdir(parents=True)
    arches = set()
    for path in packages:
        name, version, arch = (output("dpkg-deb", "-f", path, field).decode().strip()
                               for field in ("Package", "Version", "Architecture"))
        if name.endswith("-dbgsym"):
            continue
        if name not in expected or version != version_expected or not re.fullmatch(r"[a-z0-9-]+", arch):
            raise ValueError(f"Expected a binary from openobjectaudio {version_expected}, got {name} {version} {arch} in {path}")
        if arch != "all":
            arches.add(arch)
        dest = pool / f"{name}_{version.replace(':', '%3a')}_{arch}.deb"
        if dest.parent != pool or dest.exists():
            raise ValueError(f"Invalid or duplicate package name in {path}")
        shutil.copyfile(path, dest)
    if not arches:
        raise ValueError("Supply at least one architecture-specific binary")

    dist = root / "dists" / suite
    for arch in sorted(arches):
        index = dist / "main" / f"binary-{arch}"
        index.mkdir(parents=True)
        catalog = output("dpkg-scanpackages", "--arch", arch, "pool", "/dev/null", cwd=root)
        listed = set(re.findall(r"^Package: (.+)$", catalog.decode(), re.MULTILINE))
        if expected != listed:
            raise ValueError(f"Incomplete package list for {arch}: missing {sorted(expected - listed)}")
        (index / "Packages").write_bytes(catalog)
        (index / "Packages.gz").write_bytes(gzip.compress(catalog, mtime=0))

    fields = {"Origin": "OpenObjectAudio", "Label": "OpenObjectAudio", "Suite": suite, "Codename": suite,
              "Architectures": " ".join(sorted(arches)), "Components": "main"}
    options = [f"-oAPT::FTPArchive::Release::{k}={v}" for k, v in fields.items()]
    release = dist / "Release"
    release.write_bytes(output("apt-ftparchive", *options, "release", ".", cwd=dist))
    return release


def assemble(root, suite, key, packages):
    release = index_packages(root, suite, packages)
    dist = release.parent
    for mode, name in (("--clearsign", "InRelease"), ("--detach-sign", "Release.gpg")):
        subprocess.run(["gpg", "--batch", "--armor", "--local-user", key,
                        "--output", dist / name, mode, release], check=True)
    public = root / "ooa-archive-keyring.gpg"
    public.write_bytes(output("gpg", "--batch", "--export-options", "export-minimal", "--export", key))
    subprocess.run(["gpgv", "--keyring", public, dist / "InRelease"], check=True)
    subprocess.run(["gpgv", "--keyring", public, dist / "Release.gpg", release], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suite", required=True, help="distribution codename, e.g. trixie or noble")
    parser.add_argument("--key", required=True, help="full signing key fingerprint in the active GnuPG keyring")
    parser.add_argument("--output", required=True, type=Path, help="new local directory")
    parser.add_argument("packages", type=Path, nargs="+")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-z][a-z0-9-]*", args.suite):
        parser.error("invalid distribution codename")
    if not re.fullmatch(r"(?:[a-fA-F0-9]{40}|[a-fA-F0-9]{64})", args.key):
        parser.error("provide a full key fingerprint")
    target = args.output.absolute()
    if target.exists() or target.is_symlink():
        parser.error("output must be a new directory")
    with tempfile.TemporaryDirectory(dir=target.parent) as stage:
        root = Path(stage) / "repo"
        assemble(root, args.suite, args.key, args.packages)
        root.rename(target)


if __name__ == "__main__":
    main()
