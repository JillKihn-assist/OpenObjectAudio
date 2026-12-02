#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build and install pinned static libear from local archives."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile


def sha256(path):
    with path.open("rb") as data:
        return hashlib.file_digest(data, "sha256").hexdigest()


def extract(path, pin, directory, members=None):
    with path.open("rb") as data:
        if hashlib.file_digest(data, "sha256").hexdigest() != pin["archive_sha256"]:
            raise ValueError(f"{pin['project']} archive SHA-256 differs from pinned.json: {path}")
        data.seek(0)
        with tarfile.open(fileobj=data, mode="r:*") as archive:
            archive.extractall(directory, members(archive) if members else None, filter="data")
    return directory / pin["archive_root"]


def cmake_cache(build):
    values = {}
    for line in (build / "CMakeCache.txt").read_text().splitlines():
        if line.startswith(("//", "#")) or "=" not in line:
            continue
        key_type, value = line.split("=", 1)
        key, _, _ = key_type.partition(":")
        values[key] = value
    return values


def build_package(args, pin, patches, prefix, work):
    dependencies = pin["dependencies"]
    source = extract(args.libear_archive, pin, work)
    for patch in patches:
        subprocess.run(["patch", "-p1", "-f", "-F", "0"], cwd=source, input=patch, check=True)
    sources = {"libear": source}
    for name in ("eigen", "xsimd"):
        dependency = dependencies[name]
        submodule = extract(getattr(args, f"{name}_archive"), dependency, work)
        destination = source / dependency["source_directory"]
        # Git archive emits an empty directory for each gitlink.
        destination.rmdir()
        submodule.rename(destination)
        sources[name] = destination
    sources["kissfft"] = source / dependencies["kissfft"]["source_directory"]

    boost_pin = dependencies["boost"]
    boost_root = boost_pin["archive_root"]

    def boost_members(archive):
        for member in archive:
            relative = member.name.removeprefix(f"{boost_root}/")
            if (relative == "boost" or relative.startswith("boost/")
                    or relative in boost_pin["license_files"]):
                yield member

    boost = extract(args.boost_archive, boost_pin, work, boost_members)
    sources["boost"] = boost

    build = work / "build"
    staged = work / "install"
    # Apple ar/ranlib otherwise embed object and symbol table timestamps.
    env = dict(os.environ, SOURCE_DATE_EPOCH=str(pin["source_date_epoch"]), TZ="UTC", ZERO_AR_DATE="1")
    env.pop("DESTDIR", None)
    env.pop("CMAKE_INSTALL_MODE", None)
    options = {
        "BUILD_SHARED_LIBS": "OFF",
        "EAR_HIDE_INTERNAL_SYMBOLS": "ON",
        "EAR_UNIT_TESTS": "OFF",
        "EAR_EXAMPLES": "OFF",
        "EAR_PACKAGE_AND_INSTALL": "ON",
        "EAR_USE_INTERNAL_EIGEN": "ON",
        "EAR_USE_INTERNAL_XSIMD": "ON",
        "EAR_SIMD": "OFF",
        "CMAKE_BUILD_TYPE": "Release",
        # Added to each platform's default flags (MSVC needs its /EHsc /GR) and to
        # CXXFLAGS from the environment; setting CMAKE_CXX_FLAGS would replace them.
        "CMAKE_CXX_FLAGS_INIT": "-DEIGEN_MPL2_ONLY",
        "CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP": "ON",
        "CMAKE_POLICY_DEFAULT_CMP0167": "OLD",
        "Boost_NO_BOOST_CMAKE": "ON",
        "Boost_NO_SYSTEM_PATHS": "ON",
        "Boost_INCLUDE_DIR:PATH": str(boost),
        "INSTALL_INCLUDE_DIR:PATH": "include",
        "INSTALL_LIB_DIR:PATH": "lib",
    }
    configure = ["cmake", "-S", str(source), "-B", str(build),
                 f"-DCMAKE_INSTALL_PREFIX={prefix}"]
    configure.extend(f"-D{name}={value}" for name, value in options.items())
    subprocess.run(configure, env=env, check=True)
    subprocess.run(["cmake", "--build", build, "--config", "Release", "--parallel", str(args.jobs)],
                   env=env, check=True)
    subprocess.run(["cmake", "--install", build, "--config", "Release", "--prefix", staged],
                   env=env, check=True)

    (boost / "boost").rename(staged / "include" / "boost")
    for name, directory in sources.items():
        component = pin if name == "libear" else dependencies[name]
        for filename in component["license_files"]:
            destination = staged / "share" / "licenses" / name / filename
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(directory / filename, destination)

    shutil.copyfile(Path(__file__).resolve().parents[1] / "third_party/libear/NOTICE",
                    staged / "share/licenses/libear/NOTICE")

    cache = cmake_cache(build)
    configuration_keys = [name.split(":", 1)[0] for name in options]
    configuration_keys.extend(["CMAKE_GENERATOR", "CMAKE_CXX_COMPILER", "CMAKE_CXX_FLAGS", "CMAKE_CXX_FLAGS_RELEASE",
                               "CMAKE_EXE_LINKER_FLAGS", "CMAKE_OSX_ARCHITECTURES",
                               "CMAKE_CACHE_MAJOR_VERSION", "CMAKE_CACHE_MINOR_VERSION",
                               "CMAKE_CACHE_PATCH_VERSION"])
    receipt = {
        **pin,
        "configure": configure,
        "configuration": {name: cache[name] for name in configuration_keys if name in cache},
        "configuration_sha256": {"CMakeCache.txt": sha256(build / "CMakeCache.txt")},
        "environment": {name: env.get(name) for name in ("CXX", "CXXFLAGS", "LDFLAGS",
                                                         "SOURCE_DATE_EPOCH", "TZ", "ZERO_AR_DATE")},
        "sha256": {file.relative_to(staged).as_posix(): sha256(file)
                   for file in sorted(staged.rglob("*")) if file.is_file()},
    }
    (staged / "ooa-libear.json").write_text(json.dumps(receipt, indent=2) + "\n")
    staged.rename(prefix)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--libear-archive", type=Path, required=True)
    parser.add_argument("--eigen-archive", type=Path, required=True)
    parser.add_argument("--xsimd-archive", type=Path, required=True)
    parser.add_argument("--boost-archive", type=Path, required=True)
    parser.add_argument("--prefix", type=Path, required=True, help="new installation directory")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")

    manifest = Path(__file__).resolve().parents[1] / "third_party/libear/pinned.json"
    pin = json.loads(manifest.read_text())
    prefix = args.prefix.resolve()
    if prefix.exists():
        parser.error(f"installation directory already exists: {prefix}")
    try:
        patches = []
        for filename, expected in pin["patches_sha256"].items():
            patch = manifest.with_name(filename).read_bytes()
            if hashlib.sha256(patch).hexdigest() != expected:
                raise ValueError(f"{filename} SHA-256 differs from pinned.json")
            patches.append(patch)
        prefix.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".ooa-libear-", dir=prefix.parent) as temporary:
            build_package(args, pin, patches, prefix, Path(temporary))
    except (OSError, ValueError, subprocess.CalledProcessError, tarfile.TarError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    print(prefix / "ooa-libear.json")


if __name__ == "__main__":
    main()
