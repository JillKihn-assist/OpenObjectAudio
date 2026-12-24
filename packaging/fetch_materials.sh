#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
materials=${1:?Specify a destination for the SDK archives}
shift
mkdir -p "$materials"
python=${PYTHON:-python3}
if command -v sha256sum >/dev/null; then
  check=(sha256sum -c -)
else
  check=(shasum -a 256 -c -)
fi
"$python" -B tools/build_sdk.py materials "$@" | "$python" -B -c '
import json, sys
for row in json.load(sys.stdin):
    git = row.get("git")
    source = row.get("generator") or row["url"]
    print(row["sha256"], source, *((git["url"], git["commit"], git["prefix"], *git["paths"]) if git else ()))
' | tr -d '\r' | while read -r -a material; do
  sha=${material[0]}
  source=${material[1]}
  target="$materials/$sha"
  # Accept the documented filename for an offline response as well as its digest.
  if [ "$source" = tools/measure_dts_vq.py ] && [ ! -f "$target" ]; then
    target="$materials/core-vq.bin"
  fi
  if [ -f "$target" ]; then
    printf '%s  %s\n' "$sha" "$target" | "${check[@]}"
    continue
  fi
  staging=$(mktemp -d "$materials/.fetch-XXXXXXXX")
  trap 'rm -rf "$staging"' EXIT
  if [ "$source" = tools/measure_dts_vq.py ]; then
    "$python" -B "$source" "$staging/$sha"
  elif [ "${#material[@]}" -eq 2 ]; then
    curl -fsSL --retry 5 --retry-all-errors --retry-delay 5 -o "$staging/$sha" "$source"
  else
    tree="$staging/source"
    repo=${material[2]}
    commit=${material[3]}
    prefix=${material[4]}
    set -- "${material[@]:5}"
    git init -q "$tree"
    git -C "$tree" remote add origin "$repo"
    git -C "$tree" fetch -q --depth 1 --filter=blob:none origin "$commit"
    if [ "$#" -gt 0 ]; then
      git -C "$tree" sparse-checkout set --no-cone '/.gitattributes' "$@"
    fi
    git -C "$tree" -c core.autocrlf=false checkout -q "$commit"
    # Worktree attributes avoid unpacking paths outside the sparse checkout.
    GIT_NO_LAZY_FETCH=1 git -C "$tree" -c core.autocrlf=false -c core.eol=lf archive \
      --worktree-attributes --format=tar --prefix="$prefix" "$commit" "$@" > "$staging/$sha"
  fi
  printf '%s  %s\n' "$sha" "$staging/$sha" | "${check[@]}"
  mv "$staging/$sha" "$target"
  rm -rf "$staging"
  trap - EXIT
done
"$python" -B tools/build_sdk.py materials "$@" --check "$materials" > /dev/null
