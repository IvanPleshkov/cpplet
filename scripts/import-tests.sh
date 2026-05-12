#!/usr/bin/env bash
#
# Imports a curated set of test inputs from llvm/llvm-project into tests/clang/.
# The result is committed verbatim into this repo; rerun the script to refresh.
#
# Usage:
#   scripts/import-tests.sh            # pull from upstream main
#   scripts/import-tests.sh <ref>      # pull from a specific tag or branch
#
set -euo pipefail

UPSTREAM_URL="https://github.com/llvm/llvm-project.git"
# Default ref. Bump by editing this line and committing.
DEFAULT_REF="e18775051a02e368fa9163bbb84c4aa68d4f2b97"
UPSTREAM_REF="${1:-${DEFAULT_REF}}"

# Paths to import, relative to llvm-project root.
PATHS=(
    "clang/test/Preprocessor"
    "clang/test/Lexer"
    "clang/LICENSE.TXT"
)

REPO_ROOT="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
DEST="${REPO_ROOT}/tests/clang"
TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT

echo "==> fetching ${UPSTREAM_REF} (shallow, blob-less, sparse)"
# git init + fetch <ref> + checkout — works uniformly for SHA, tag, or branch,
# unlike `git clone --branch` which rejects raw commit SHAs.
git -C "${TMP}" init -q llvm-project
cd "${TMP}/llvm-project"
git remote add origin "${UPSTREAM_URL}"
git config core.sparseCheckout true

# Non-cone mode uses gitignore-style patterns; leading '/' anchors to repo root
# and is required for single-file paths like clang/LICENSE.TXT.
SPARSE_PATTERNS=()
for p in "${PATHS[@]}"; do SPARSE_PATTERNS+=("/${p}"); done
git sparse-checkout init --no-cone
git sparse-checkout set --no-cone "${SPARSE_PATTERNS[@]}"

git fetch --depth=1 --filter=blob:none origin "${UPSTREAM_REF}"
git checkout -q FETCH_HEAD
SHA="$(git rev-parse HEAD)"
echo "==> upstream HEAD = ${SHA}"

echo "==> replacing ${DEST}"
rm -rf "${DEST}"
mkdir -p "${DEST}"

for p in "${PATHS[@]}"; do
    src="${TMP}/llvm-project/${p}"
    case "$p" in
        clang/test/*) rel="${p#clang/test/}" ;;
        clang/*)      rel="${p#clang/}" ;;
        *)            rel="$p" ;;
    esac
    dst="${DEST}/${rel}"
    mkdir -p "$(dirname "${dst}")"
    cp -R "${src}" "${dst}"
done

{
    echo "# Managed by scripts/import-tests.sh. Do not edit by hand."
    echo "upstream: ${UPSTREAM_URL}"
    echo "ref:      ${UPSTREAM_REF}"
    echo "commit:   ${SHA}"
    echo "date:     $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "paths:"
    for p in "${PATHS[@]}"; do echo "  - ${p}"; done
} > "${DEST}/UPSTREAM.txt"

files=$(find "${DEST}" -type f | wc -l | tr -d ' ')
size=$(du -sh "${DEST}" | awk '{print $1}')
echo "==> done"
echo "    destination:    ${DEST}"
echo "    imported sha:   ${SHA}"
echo "    files imported: ${files}"
echo "    total size:     ${size}"
