#!/bin/bash
# Starts the desktop host in the container, in the game directory work/gamedir (pun.exe + dvd_pc -> /game/dvd_pc).
# Usage: scripts/run_host.sh [seconds, default 120] [VAR=value ...]   (e.g. PUNISHER_D3DTRACE=1 HLE_REGTRACE=1)
# GAME_DIR: game installation to mount on /game (the directory holding dvd_pc/); without it, the path written in
# work/game_dir.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="${1:-120}"; shift || true
GAME_DIR="${GAME_DIR:-$(cat "$ROOT/work/game_dir" 2>/dev/null || true)}"
[ -d "$GAME_DIR/dvd_pc" ] || { echo "set GAME_DIR (or work/game_dir) to the game installation, the directory holding dvd_pc/" >&2; exit 1; }
mkdir -p "$ROOT/work/gamedir"
ln -sfn /game/dvd_pc "$ROOT/work/gamedir/dvd_pc"
cp -u "$ROOT/work/punisher.analysis.exe" "$ROOT/work/gamedir/pun.exe"
ENVS=(-e HOME=/tmp -e SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-dummy}" -e SDL_AUDIODRIVER="${SDL_AUDIODRIVER:-dummy}")
for kv in "$@"; do ENVS+=(-e "$kv"); done
# The timeout runs inside the container (with --init): outside it would kill only the docker client, leaving the game running.
docker run --rm --init --user "$(id -u):$(id -g)" "${ENVS[@]}" -v "$ROOT:/src" -v "$GAME_DIR:/game:ro" \
  -w /src/work/gamedir punisher-build timeout -s KILL "$T" /src/build/host/punisher pun.exe
