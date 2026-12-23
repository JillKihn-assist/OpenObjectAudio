#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
materials=${1:?Specify a destination for the SDK archives}
shift
mkdir -p "$materials"
python3 tools/build_sdk.py materials "$@" | python3 -c '
import json, sys
for row in json.load(sys.stdin):
    git = row.get("git")
    print(row["sha256"], row["url"], *((git["url"], git["commit"], git["prefix"], *git["paths"]) if git else ()))
' | while read -r -a material; do
  sha=${material[0]}
  url=${material[1]}
  if [ -f "$materials/$sha" ]; then
    printf '%s  %s\n' "$sha" "$materials/$sha" | shasum -a 256 -c -
    continue
  fi
  staging=$(mktemp -d "$materials/.fetch-XXXXXXXX")
  trap 'rm -rf "$staging"' EXIT
  if [ "${#material[@]}" -eq 2 ]; then
    curl -fsSL --retry 5 --retry-all-errors --retry-delay 5 -o "$staging/$sha" "$url"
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
  printf '%s  %s\n' "$sha" "$staging/$sha" | shasum -a 256 -c -
  mv "$staging/$sha" "$materials/$sha"
  rm -rf "$staging"
  trap - EXIT
done
python3 tools/build_sdk.py materials "$@" --check "$materials" > /dev/null
