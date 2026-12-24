#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stable ABI acceptance: swap a candidate libooa with a baseline in both directions.

`run` takes two installed SDKs of the same platform, the baseline (an earlier
ABI) and the candidate, and checks on this machine:

  install    each SDK still works after moving its prefix, the libraries keep
             one loader name, and a host built against an installed prefix
             keeps running when that prefix is upgraded or downgraded in place
  swap       tests/abi/acceptance/host.c built against each SDK header runs
             on each library: negotiation and table bounds, capability
             semantics, backend error statuses and real calls (host frames,
             scene rendering, decoding, TrueHD reading where available)
  python     each SDK's Python wrapper loads each library and agrees with the
             C host on every capability
  semantics  capability IDs stay contiguous, append-only and named as in each
             header; every probe reads the same for both hosts of a library

Every failure names its platform, cell, check and source location (host.c line
or tool step). Probes that differ between the two libraries are listed for
review without failing: they are behaviour changes, not breakage.

`merge` combines the reports of several platforms, checks that they describe
the same candidate and that every required platform is present, and prints one
matrix. Freezing the ABI is a separate review; this tool supplies its evidence.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform as host_platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HOST_SOURCE = ROOT / "tests" / "abi" / "acceptance"
HOST_FILE = "tests/abi/acceptance/host.c"
PYTHON_HOST = HOST_SOURCE / "python_host.py"
ROLES = ("baseline", "candidate")
TEXT_SUFFIXES = {".cmake", ".pc", ".txt", ".json", ".py", ".h", ".hpp"}


def platform_name() -> str:
    system = {"darwin": "macos", "win32": "windows"}.get(sys.platform, "linux" if sys.platform.startswith("linux")
                                                          else sys.platform)
    machine = host_platform.machine().lower()
    machine = {"amd64": "x86_64", "x64": "x86_64", "aarch64": "arm64"}.get(machine, machine)
    return f"{system}-{machine}"


class Report:
    def __init__(self, platform: str):
        self.platform = platform
        self.failures: list[dict] = []
        self.passed: list[dict] = []
        self.review: list[dict] = []
        self.cells: dict[str, dict] = {}

    def check(self, ok: bool, check: str, where: str, detail: str, cell: str = "-") -> bool:
        entry = {"platform": self.platform, "cell": cell, "check": check, "where": where, "detail": detail}
        (self.passed if ok else self.failures).append(entry)
        return ok

    def note(self, check: str, where: str, detail: str, cell: str = "-") -> None:
        self.review.append({"platform": self.platform, "cell": cell, "check": check, "where": where,
                            "detail": detail})


def run(command, **kwargs) -> subprocess.CompletedProcess:
    print("+", " ".join(str(part) for part in command), flush=True)
    return subprocess.run([str(part) for part in command], **kwargs)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def text_sha256(path: Path) -> str:
    """Hash with LF line ends, so a CRLF checkout on Windows gives the same value."""
    return hashlib.sha256(path.read_bytes().replace(b"\r\n", b"\n")).hexdigest()


def capability_names(header: Path) -> list[str]:
    """The OOA_CAP_* enumerators of one ooa.h, in value order."""
    text = re.sub(r"/\*.*?\*/", "", header.read_text(encoding="utf-8"), flags=re.S)
    match = re.search(r"enum\s*\{\s*(OOA_CAP_DECODE\b.*?)\}", text, flags=re.S)
    if not match:
        sys.exit(f"{header}: no OOA_CAP_ enumeration")
    names = [part.strip() for part in match.group(1).split(",") if part.strip()]
    if any("=" in name or not name.startswith("OOA_CAP_") for name in names):
        sys.exit(f"{header}: OOA_CAP_ enumeration has explicit values or foreign names")
    return [name[len("OOA_CAP_"):].lower() for name in names]


def header_minor(header: Path) -> int:
    match = re.search(r"#define\s+OOA_ABI_MINOR\s+(\d+)u", header.read_text(encoding="utf-8"))
    if not match:
        sys.exit(f"{header}: no OOA_ABI_MINOR")
    return int(match.group(1))


def shared_library(prefix: Path) -> Path:
    if sys.platform == "win32":
        candidates = [prefix / "bin" / "ooa.dll", prefix / "bin" / "libooa.dll"]
    elif sys.platform == "darwin":
        candidates = sorted((prefix / "lib").glob("libooa*.dylib"), key=lambda p: (p.is_symlink(), len(p.name)))
    else:
        candidates = sorted([*prefix.glob("lib*/libooa.so.*")], key=lambda p: (p.is_symlink(), len(p.name)))
    for path in candidates:
        if path.is_file():
            return path.resolve()
    sys.exit(f"no shared libooa under {prefix}")


def loader_name(library: Path) -> str | None:
    """The name a linked host records: SONAME, install name or DLL name."""
    if sys.platform == "win32":
        return library.name.lower()
    tool = ["otool", "-D", library] if sys.platform == "darwin" else ["readelf", "-d", library]
    try:
        out = subprocess.run([str(p) for p in tool], check=True, capture_output=True, text=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return None
    if sys.platform == "darwin":
        lines = [line.strip() for line in out.splitlines()[1:] if line.strip()]
        return Path(lines[0]).name if lines else None
    match = re.search(r"\(SONAME\).*\[(.+?)\]", out)
    return match.group(1) if match else None


class Sdk:
    def __init__(self, role: str, prefix: Path):
        self.role = role
        self.prefix = prefix
        self.header = prefix / "include" / "ooa" / "ooa.h"
        if not self.header.is_file():
            sys.exit(f"{role}: {self.header} missing")
        configs = [p for p in prefix.rglob("OpenObjectAudioConfig.cmake") if p.is_file()]
        if len(configs) != 1:
            sys.exit(f"{role}: expected one OpenObjectAudioConfig.cmake under {prefix}, found {len(configs)}")
        self.config_dir = configs[0].parent
        self.library = shared_library(prefix)
        wrappers = [p.parent.parent for p in prefix.rglob("ooa/__init__.py")]
        self.python = wrappers[0] if len(wrappers) == 1 else None
        self.minor = header_minor(self.header)
        self.caps = capability_names(self.header)

    def describe(self) -> dict:
        return {"prefix": str(self.prefix), "abi_minor": self.minor, "header_sha256": text_sha256(self.header),
                "library": str(self.library), "library_sha256": sha256(self.library),
                "loader_name": loader_name(self.library), "capabilities": len(self.caps),
                "python": str(self.python) if self.python else None}


def library_environment(library_dir: Path | None) -> dict:
    env = os.environ.copy()
    if library_dir is None:
        for key in ("LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH"):
            env.pop(key, None)
        return env
    if sys.platform == "win32":
        env["PATH"] = str(library_dir) + os.pathsep + env.get("PATH", "")
    else:
        key = "DYLD_LIBRARY_PATH" if sys.platform == "darwin" else "LD_LIBRARY_PATH"
        env[key] = str(library_dir)
    return env


def text_mentions(prefix: Path, needle: str) -> list[str]:
    found = []
    for path in prefix.rglob("*"):
        if not path.is_file() or path.is_symlink() or path.suffix.lower() not in TEXT_SUFFIXES:
            continue
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            continue
        found += [f"{path.relative_to(prefix)}:{n}" for n, line in enumerate(lines, 1) if needle in line]
    return found


def build_host(sdk: Sdk, build: Path, report: Report, cell: str) -> Path | None:
    configure = run(["cmake", "-S", HOST_SOURCE, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                     f"-DOpenObjectAudio_DIR:PATH={sdk.config_dir}"], capture_output=True, text=True)
    step = configure
    if configure.returncode == 0:
        step = run(["cmake", "--build", build, "--config", "Release"], capture_output=True, text=True)
    if step.returncode != 0:
        log = (step.stdout + step.stderr).strip().splitlines()[-12:]
        report.check(False, "install.consume", f"cmake {build.name}", "\n".join(log), cell)
        return None
    program, linked = [Path(p) for p in (build / "host-Release.txt").read_text(encoding="utf-8").splitlines()]
    inside = os.path.normcase(str(linked.resolve())).startswith(os.path.normcase(str(sdk.prefix.resolve())))
    report.check(inside, "install.consume", f"cmake {build.name}",
                 f"host links {linked}, expected a library in {sdk.prefix}", cell)
    return program


def parse_records(stdout: str) -> list[dict]:
    records = []
    for line in stdout.splitlines():
        line = line.strip()
        if line.startswith("{"):
            try:
                records.append(json.loads(line))
            except json.JSONDecodeError:
                records.append({"garbled": line})
    return records


def run_host(program: Path, library: Path, library_dir: Path | None, fixtures: Path, report: Report,
             cell: str) -> dict:
    try:
        result = run([program, fixtures], env=library_environment(library_dir), capture_output=True, text=True,
                     timeout=600)
    except subprocess.TimeoutExpired:
        report.check(False, "swap.timeout", HOST_FILE, "the host ran longer than 600 s", cell)
        return {"exit": None, "facts": {}, "probes": {}, "probe_lines": {}, "checks": 0, "failed": 1}
    records = parse_records(result.stdout)
    facts = {r["fact"]: r for r in records if "fact" in r}
    done = next((r for r in records if "done" in r), None)
    fatal = next((r for r in records if "fatal" in r), None)
    if fatal:
        report.check(False, "swap.fatal", f"{HOST_FILE}:{fatal.get('line')}", fatal["fatal"], cell)
    elif not done:
        tail = (result.stderr or result.stdout).strip().splitlines()[-6:]
        report.check(False, "swap.crash", HOST_FILE, f"exit {result.returncode}: " + " | ".join(tail), cell)
    loaded = facts.get("abi", {}).get("library")
    same = bool(loaded) and Path(loaded).exists() and os.path.samefile(loaded, library)
    report.check(same, "swap.loaded", "tool: run_host", f"loaded {loaded}, expected {library}", cell)
    for r in records:
        if "check" in r:
            report.check(r["ok"], r["check"], f"{HOST_FILE}:{r['line']}", r["detail"], cell)
    probes: dict[str, list[str]] = {}
    lines: dict[str, int] = {}
    for r in records:
        if "probe" in r:
            probes.setdefault(r["probe"], []).append(r["detail"])
            lines.setdefault(r["probe"], r["line"])
    return {"exit": result.returncode, "facts": facts, "probes": probes, "probe_lines": lines,
            "checks": sum(1 for r in records if "check" in r),
            "failed": sum(1 for r in records if "check" in r and not r["ok"])}


def run_python(wrapper: Sdk, library: Sdk, c_cell: dict, report: Report, cell: str) -> dict | None:
    if not wrapper.python:
        return None
    result = run([sys.executable, "-I", "-B", PYTHON_HOST, wrapper.python, library.library], capture_output=True,
                 text=True, timeout=300)
    try:
        out = json.loads(result.stdout.strip().splitlines()[-1])
    except (IndexError, json.JSONDecodeError):
        report.check(False, "python.load", "tests/abi/acceptance/python_host.py",
                     f"exit {result.returncode}: {result.stderr.strip()[-400:]}", cell)
        return None
    if not report.check("error" not in out, "python.load", "tests/abi/acceptance/python_host.py",
                        out.get("error", "loaded"), cell):
        return out
    features = out["features"]
    report.check(features == wrapper.caps, "python.names", "python/ooa/__init__.py FEATURES",
                 first_difference(features, wrapper.caps, "wrapper", "header"), cell)
    abi = c_cell["facts"].get("abi", {})
    report.check(out["abi"] == [1, abi.get("library_minor")], "python.abi", "python/ooa/__init__.py Library",
                 f"wrapper reports {out['abi']}, C host 1.{abi.get('library_minor')}", cell)
    caps = c_cell["facts"].get("capabilities", {})
    status, supported = caps.get("status", []), caps.get("supported", [])
    wrong = []
    for index, name in enumerate(features):
        if index >= len(status):
            break
        c_view = None if status[index] != 0 else bool(supported[index])
        py_view = out["support"].get(name)
        # The wrapper may hide a feature from a library older than the feature's ABI.
        if py_view != c_view and not (py_view is None and c_view is False and not supported[index]):
            wrong.append(f"{index} {name}: python {py_view}, C {c_view}")
    report.check(not wrong, "python.capabilities", "python/ooa/__init__.py feature_support",
                 "; ".join(wrong[:8]) or "all features agree", cell)
    return out


def first_difference(a: list, b: list, a_name: str, b_name: str) -> str:
    for index, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return f"index {index}: {a_name} {x}, {b_name} {y}"
    if len(a) != len(b):
        return f"{a_name} has {len(a)} entries, {b_name} {len(b)}"
    return "identical"


def recognised(cell: dict) -> list[int]:
    status = cell["facts"].get("capabilities", {}).get("status", [])
    return [i for i, s in enumerate(status) if s == 0]


def semantics(report: Report, sdks: dict[str, Sdk], cells: dict[str, dict]) -> None:
    for lib in ROLES:
        a, b = cells.get(f"baseline-host/{lib}-lib"), cells.get(f"candidate-host/{lib}-lib")
        if not a or not b:
            continue
        cell = f"*-host/{lib}-lib"
        sa, sb = (c["facts"].get("capabilities", {}) for c in (a, b))
        report.check(sa.get("status") == sb.get("status") and sa.get("supported") == sb.get("supported"),
                     "capability.host_independent", "tool: semantics",
                     first_difference(sa.get("status", []), sb.get("status", []), "baseline host", "candidate host"),
                     cell)
        for name in sorted(set(a["probes"]) | set(b["probes"])):
            pa, pb = a["probes"].get(name), b["probes"].get(name)
            line = a["probe_lines"].get(name) or b["probe_lines"].get(name)
            report.check(pa == pb, "probe.host_independent", f"{HOST_FILE}:{line}",
                         f"{name}: baseline host {pa}, candidate host {pb}", cell)
        ids = recognised(b)
        report.check(ids == list(range(len(ids))), "capability.contiguous", "tool: semantics",
                     f"{lib} library recognises {ids[:3]}…{ids[-3:]} ({len(ids)} IDs)", cell)
        names = sdks[lib].caps
        report.check(len(ids) == len(names), "capability.header_count", f"{sdks[lib].header}",
                     f"{lib} library recognises {len(ids)} features, its header names {len(names)}", cell)
    base, cand = sdks["baseline"], sdks["candidate"]
    report.check(cand.caps[:len(base.caps)] == base.caps, "capability.append_only", "include/ooa/ooa.h OOA_CAP_",
                 first_difference(base.caps, cand.caps[:len(base.caps)], "baseline", "candidate"))
    host = "candidate-host"
    b_cell, c_cell = cells.get(f"{host}/baseline-lib"), cells.get(f"{host}/candidate-lib")
    if b_cell and c_cell:
        fb, fc = b_cell["facts"].get("abi", {}), c_cell["facts"].get("abi", {})
        report.check(fc.get("library_minor", -1) >= fb.get("library_minor", 1 << 30), "abi.order", "tool: semantics",
                     f"baseline 1.{fb.get('library_minor')}, candidate 1.{fc.get('library_minor')}")
        report.check(fc.get("required", -1) >= fb.get("required", 1 << 30), "table.append_only", "tool: semantics",
                     f"baseline table {fb.get('required')} bytes, candidate {fc.get('required')}")
        sb = b_cell["facts"].get("capabilities", {}).get("supported", [])
        sc = c_cell["facts"].get("capabilities", {}).get("supported", [])
        for index in range(min(len(base.caps), len(sb), len(sc))):
            if sb[index] != sc[index]:
                report.note("capability.supported_changed", "tool: semantics",
                            f"{base.caps[index]}: baseline {sb[index]}, candidate {sc[index]}")
        for name in sorted(set(b_cell["probes"]) | set(c_cell["probes"])):
            pb, pc = b_cell["probes"].get(name), c_cell["probes"].get(name)
            if pb != pc:
                line = c_cell["probe_lines"].get(name) or b_cell["probe_lines"].get(name)
                report.note("probe.library_changed", f"{HOST_FILE}:{line}",
                            f"{name}: baseline library {pb}, candidate library {pc}")


def write_fixtures(directory: Path) -> None:
    directory.mkdir(parents=True)
    shutil.copyfile(ROOT / "tests" / "c_api_mono.ac3", directory / "c_api_mono.ac3")
    # The TrueHD generators live with the tests; run them in a child so their
    # imports stay out of this process.
    script = ("import sys; from pathlib import Path\n"
              f"sys.path.insert(0, {str(ROOT / 'tests')!r})\n"
              "from truehd_c_api import fixtures\n"
              "out = Path(sys.argv[1])\n"
              "for name, data in fixtures():\n"
              "    if name in ('mixed.thd', 'timeline.thd'): (out / name).write_bytes(data)\n")
    run([sys.executable, "-B", "-c", script, directory], check=True)


def replace_tree(source: Path, destination: Path) -> None:
    shutil.rmtree(destination)
    shutil.copytree(source, destination, symlinks=True)


def in_place(report: Report, first: Sdk, second: Sdk, work: Path, fixtures: Path, swap_cell: dict | None,
             name: str) -> dict | None:
    """Build against an installed prefix, then install another SDK over it."""
    prefix = work / f"{name} prefix"
    shutil.copytree(first.prefix, prefix, symlinks=True)
    staged = Sdk(first.role, prefix)
    cell = f"{first.role}-host/{second.role}-lib ({name})"
    program = build_host(staged, work / f"{name}-host", report, cell)
    if not program:
        return None
    replace_tree(second.prefix, prefix)
    installed = shared_library(prefix)
    # Linux and macOS follow the host's RPATH into the prefix; Windows
    # installs put the prefix's bin directory on PATH.
    library_dir = installed.parent if sys.platform == "win32" else None
    result = run_host(program, installed, library_dir, fixtures, report, cell)
    if swap_cell:
        same = result["facts"].get("capabilities") == swap_cell["facts"].get("capabilities") and \
            result["probes"] == swap_cell["probes"] and result["failed"] == swap_cell["failed"]
        report.check(same, f"install.{name}", "tool: in_place",
                     f"in-place {name} differs from the swapped run of the same host and library", cell)
    return result


def command_run(args: argparse.Namespace) -> int:
    work = args.work.resolve()
    if work.exists() and any(work.iterdir()):
        sys.exit(f"{work} must be new or empty")
    work.mkdir(parents=True, exist_ok=True)
    report = Report(args.platform or platform_name())
    originals = {"baseline": args.baseline.resolve(), "candidate": args.candidate.resolve()}

    # Install migration: every later step uses SDKs moved to a path with a space.
    sdks: dict[str, Sdk] = {}
    for role, prefix in originals.items():
        Sdk(role, prefix)  # validates the original layout
        moved = work / f"{role} SDK"
        shutil.copytree(prefix, moved, symlinks=True)
        mentions = sorted({*text_mentions(moved, str(prefix)), *text_mentions(moved, prefix.as_posix())})
        report.check(not mentions, "install.relocatable", mentions[0] if mentions else "tool: install",
                     f"{len(mentions)} installed text lines name the original prefix {prefix}", f"{role} SDK")
        sdks[role] = Sdk(role, moved)
    names = {role: sdk.describe()["loader_name"] for role, sdk in sdks.items()}
    report.check(names["baseline"] is not None and names["baseline"] == names["candidate"], "install.loader_name",
                 "tool: loader_name", f"baseline {names['baseline']}, candidate {names['candidate']}")

    fixtures = work / "fixtures"
    write_fixtures(fixtures)
    programs = {role: build_host(sdk, work / f"{role}-host", report, f"{role}-host") for role, sdk in sdks.items()}
    cells: dict[str, dict] = {}
    for host, program in programs.items():
        if not program:
            continue
        for lib, sdk in sdks.items():
            name = f"{host}-host/{lib}-lib"
            cells[name] = run_host(program, sdk.library, sdk.library.parent, fixtures, report, name)
            py = run_python(sdks[host], sdk, cells[name], report, f"{host}-python/{lib}-lib")
            if py is not None:
                cells[name]["python"] = {k: py.get(k) for k in ("abi", "version", "error")}
    semantics(report, sdks, cells)
    upgrade = in_place(report, sdks["baseline"], sdks["candidate"], work, fixtures,
                       cells.get("baseline-host/candidate-lib"), "upgrade")
    downgrade = in_place(report, sdks["candidate"], sdks["baseline"], work, fixtures,
                         cells.get("candidate-host/baseline-lib"), "downgrade")
    for key, value in (("baseline-host/candidate-lib (upgrade)", upgrade),
                       ("candidate-host/baseline-lib (downgrade)", downgrade)):
        if value:
            cells[key] = value

    candidate = sdks["candidate"].describe()
    output = {
        "platform": report.platform,
        "candidate": {**candidate, "commit": args.candidate_commit,
                      "library_version": cells.get("candidate-host/candidate-lib", {}).get("facts", {})
                      .get("capabilities", {}).get("version")},
        "baseline": {**sdks["baseline"].describe(), "commit": args.baseline_commit},
        "cells": {name: {"exit": c["exit"], "checks": c["checks"], "failed": c["failed"],
                         "abi": c["facts"].get("abi"), "python": c.get("python")} for name, c in cells.items()},
        "failures": report.failures, "review": report.review, "passed": len(report.passed),
    }
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(output, indent=2) + "\n", encoding="utf-8")
    print(markdown([output]))
    return 1 if report.failures else 0


def markdown(reports: list[dict]) -> str:
    lines = ["| Platform | Host header | Library | Checks | Failed |", "| --- | --- | --- | ---: | ---: |"]
    for r in reports:
        for name, cell in sorted(r["cells"].items()):
            abi = cell.get("abi") or {}
            host, lib = name.split("/", 1)
            lines.append(f"| {r['platform']} | {host} 1.{abi.get('header_minor', '?')} | {lib} "
                         f"1.{abi.get('library_minor', '?')} | {cell['checks']} | {cell['failed']} |")
    failures = [f for r in reports for f in r["failures"]]
    review = [f for r in reports for f in r["review"]]
    lines.append("")
    lines.append(f"{len(failures)} failures, {len(review)} changes for review, "
                 f"{sum(r['passed'] for r in reports)} passed checks.")
    for title, entries in (("Failures", failures), ("For review", review)):
        if entries:
            lines += ["", f"{title}:"]
            lines += [f"- [{e['platform']}] {e['cell']} · {e['check']} · {e['where']} · {e['detail']}"
                      for e in entries]
    return "\n".join(lines)


def command_merge(args: argparse.Namespace) -> int:
    reports = [json.loads(path.read_text(encoding="utf-8")) for path in args.reports]
    problems = []
    keys = ("header_sha256", "abi_minor", "commit", "library_version")
    first = reports[0]["candidate"] if reports else {}
    for r in reports:
        for key in keys:
            if r["candidate"].get(key) != first.get(key):
                problems.append(f"{r['platform']}: candidate {key} {r['candidate'].get(key)} differs from "
                                f"{reports[0]['platform']} {first.get(key)}")
        if r["baseline"].get("header_sha256") != reports[0]["baseline"].get("header_sha256"):
            problems.append(f"{r['platform']}: baseline header differs from {reports[0]['platform']}")
    present = {r["platform"].split("-", 1)[0] for r in reports}
    missing = [p for p in args.require.split(",") if p and p not in present]
    problems += [f"no report for {p}" for p in missing]
    text = markdown(reports)
    if problems:
        text += "\n\nMatrix problems:\n" + "\n".join(f"- {p}" for p in problems)
    print(text)
    if args.output:
        args.output.write_text(text + "\n", encoding="utf-8")
    failed = problems or any(r["failures"] for r in reports)
    return 1 if failed else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    one = sub.add_parser("run", help="swap two installed SDKs on this machine")
    one.add_argument("--baseline", type=Path, required=True, help="installed SDK of the earlier ABI")
    one.add_argument("--candidate", type=Path, required=True, help="installed SDK under acceptance")
    one.add_argument("--work", type=Path, required=True, help="new or empty working directory")
    one.add_argument("--report", type=Path, help="JSON report to write")
    one.add_argument("--platform", help="label for this machine, default os-arch")
    one.add_argument("--candidate-commit", help="commit the candidate SDK was built from")
    one.add_argument("--baseline-commit", help="commit the baseline SDK was built from")
    many = sub.add_parser("merge", help="combine reports from several platforms")
    many.add_argument("reports", type=Path, nargs="+")
    many.add_argument("--require", default="linux,macos,windows", help="platforms that must be present")
    many.add_argument("--output", type=Path, help="Markdown matrix to write")
    args = parser.parse_args()
    return command_run(args) if args.command == "run" else command_merge(args)


if __name__ == "__main__":
    sys.exit(main())
