#!/bin/bash
# Puts together the files to copy to the R36S SD card (EASYROMS partition, ports/ directory):
#   work/r36s/ports/The Punisher.sh
#   work/r36s/ports/punisher/{punisher, pun.exe, punisher.gptk, libs/}
# dvd_pc/ is not copied here (1.9 GB): copy it from the game installation to ports/punisher/dvd_pc on the card.
# Runs in the punisher-build container after scripts/build_r36s.sh (it takes SDL2_ttf from the arm64 sysroot, in
# case the device lacks it). Everything lands in work/, which git ignores: pun.exe is derived from the game.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/work/r36s/ports"
BIN="$ROOT/build/r36s/punisher"
EXE="$ROOT/work/punisher.analysis.exe"
[ -f "$BIN" ] || { echo "missing $BIN: run scripts/build_r36s.sh" >&2; exit 1; }
[ -f "$EXE" ] || { echo "missing $EXE: run scripts/prepare_exe.py" >&2; exit 1; }
rm -rf "$OUT"
mkdir -p "$OUT/punisher/libs"
cp "$ROOT/ports/r36s/The Punisher.sh" "$OUT/"
cp "$ROOT/ports/r36s/punisher/punisher.gptk" "$OUT/punisher/"
aarch64-linux-gnu-strip -o "$OUT/punisher/punisher" "$BIN"
cp "$EXE" "$OUT/punisher/pun.exe"
cp -L /opt/sysroot-arm64/usr/lib/aarch64-linux-gnu/libSDL2_ttf-2.0.so.0 "$OUT/punisher/libs/"
du -sh "$OUT"/punisher/* | sed "s|$ROOT/||"
