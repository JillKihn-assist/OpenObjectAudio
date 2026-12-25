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

# Each fetch owns its staging directory, including the measurement's source archive.
fetch_material() (
  sha=$1
  kind=$2
  shift 2
  target="$materials/$sha"
  # Accept the documented filename for an offline response as well as its digest.
  if [ "$kind" = measure ] && [ ! -f "$target" ]; then
    target="$materials/core-vq.bin"
  fi
  if [ -f "$target" ]; then
    printf '%s  %s\n' "$sha" "$target" | "${check[@]}"
    return
  fi
  staging=$(mktemp -d "$materials/.fetch-XXXXXXXX")
  trap 'rm -rf "$staging"' EXIT
  if [ "$kind" = measure ]; then
    generator=$1
    source_sha=$2
    source_url=$3
    fetch_material "$source_sha" url "$source_url"
    "$python" -B "$generator" "$staging/$sha" --dcadec-archive "$materials/$source_sha"
  elif [ "$kind" = url ]; then
    curl -fsSL --retry 5 --retry-all-errors --retry-delay 5 -o "$staging/$sha" "$1"
  else
    tree="$staging/source"
    repo=$1
    commit=$2
    prefix=$3
    shift 3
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
)

# A CMake-only table is outside the SDK manifest. Return its verified local path.
if [ "${1:-}" = --source-pin ]; then
  source_pin=$("$python" -B -c '
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    pin = json.load(f)
print(pin["source_sha256"], pin["source_url"])
' "$2")
  read -r sha url <<< "$source_pin"
  fetch_material "$sha" url "$url" >&2
  printf '%s\n' "$materials/$sha"
  exit
fi

"$python" -B tools/build_sdk.py materials "$@" | "$python" -B -c '
import json, sys
for row in json.load(sys.stdin):
    if "generator" in row:
        source = row["measurement_source"]
        print(row["sha256"], "measure", row["generator"], source["sha256"], source["url"])
    elif "git" in row:
        git = row["git"]
        print(row["sha256"], "git", git["url"], git["commit"], git["prefix"], *git["paths"])
    else:
        print(row["sha256"], "url", row["url"])
' | tr -d '\r' | while read -r -a material; do
  fetch_material "${material[@]}"
done
"$python" -B tools/build_sdk.py materials "$@" --check "$materials" > /dev/null
