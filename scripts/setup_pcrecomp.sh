#!/bin/bash
# Prepares pcrecomp at the pinned commit with the patches of patches/pcrecomp/ applied.
# Usage: scripts/setup_pcrecomp.sh [destination]   (default: work/pcrecomp, ignored by git)
# The checkout is redone only when the patches change (their hash is the marker).
# Works on the host and in the container (needs only git and bash).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="${1:-$ROOT/work/pcrecomp}"
PC_REPO="${PCRECOMP_REPO:-https://github.com/sp00nznet/pcrecomp.git}"
PC_COMMIT=35548b8
PATCHKEY=$(cat "$ROOT"/patches/pcrecomp/*.patch | tr -d '\r' | sha1sum | cut -d' ' -f1)
if [ "$(cat "$DEST/.punisher-patched" 2>/dev/null)" = "$PATCHKEY" ]; then
  echo "pcrecomp already set up in $DEST ($(git -C "$DEST" log -1 --format=%h))"; exit 0
fi
rm -rf "$DEST"
git clone -q "$PC_REPO" "$DEST"
git -C "$DEST" checkout -q "$PC_COMMIT"
git -C "$DEST" -c user.name=build -c user.email=build@localhost am -q --3way "$ROOT"/patches/pcrecomp/*.patch
echo "$PATCHKEY" > "$DEST/.punisher-patched"
echo "pcrecomp $PC_COMMIT + $(ls "$ROOT"/patches/pcrecomp/*.patch | wc -l) patch -> $DEST ($(git -C "$DEST" log -1 --format=%h))"
