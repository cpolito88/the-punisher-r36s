#!/bin/bash
# Builds The Punisher: lifted code + win32hle + native CRT + host. Runs in the punisher-build container:
#   docker run --rm --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:/src" -w /src punisher-build \
#     scripts/build_host.sh [lifted code directory, default work/lift/gen]
# TARGET=host (default): desktop Linux in the container's architecture -> build/host/punisher.
# TARGET=r36s: aarch64 for the R36S (cross-compiled, -O2 -mcpu=cortex-a35 for lifted code and runtime, linked against the arm64 sysroot of the
# image; the device's own SDL2/EGL/GLES2 are used at run time) -> build/r36s/punisher. scripts/build_r36s.sh does this.
# Lifted code objects are rebuilt only when their .c changed.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GEN="${1:-$ROOT/work/lift/gen}"
TARGET="${TARGET:-host}"
OUT="$ROOT/build/$TARGET"
PC="$ROOT/work/pcrecomp/runtime/recomp32"
JOBS="${JOBS:-4}"
mkdir -p "$OUT/guest" "$OUT/rt" "$OUT/gen"
[ -f "$PC/recomp_types.h" ] || "$ROOT/scripts/setup_pcrecomp.sh"
case "$TARGET" in
  host)
    CC=gcc
    GUEST_OPT="${GUEST_OPT:--O1}"
    RT_OPT="${RT_OPT:--O1}"
    SDLCF="$(pkg-config --cflags sdl2 SDL2_ttf)"
    SDL="$(pkg-config --libs sdl2 SDL2_ttf) -lEGL -lGLESv2 -lz" ;;
  r36s)
    CC=aarch64-linux-gnu-gcc
    GUEST_OPT="${GUEST_OPT:--O2 -mcpu=cortex-a35}"
    RT_OPT="${RT_OPT:--O2 -mcpu=cortex-a35}"      # the runtime (renderer, batching) runs every draw: optimised too
    SR=/opt/sysroot-arm64
    LIBD="$SR/usr/lib/aarch64-linux-gnu"
    [ -d "$LIBD" ] || { echo "no arm64 sysroot in $SR: rebuild the image (docker/Dockerfile.build)" >&2; exit 1; }
    SDLCF="-D_REENTRANT -I$SR/usr/include/SDL2 -idirafter $SR/usr/include -idirafter $SR/usr/include/aarch64-linux-gnu"
    # sonames, not the -dev symlinks: the device provides libSDL2-2.0.so.0, libEGL.so.1, libGLESv2.so.2, ...
    SDL="-L$LIBD -L$SR/lib/aarch64-linux-gnu -Wl,--allow-shlib-undefined -l:libSDL2-2.0.so.0 -l:libSDL2_ttf-2.0.so.0 -l:libEGL.so.1 -l:libGLESv2.so.2 -l:libz.so.1" ;;
  *) echo "unknown TARGET: $TARGET (host | r36s)" >&2; exit 2 ;;
esac
# RECOMP_X87_WINDOW: the x87 stack is a window over a buffer (a push or pop moves an index), instead of eight
# registers and their int64 shadows shifted at every push and pop. Every object must agree on it.
COMMON="-I$PC -I$GEN -fwrapv -fno-strict-aliasing -ffp-contract=off -DRECOMP_X87_WINDOW"
t0=$(date +%s); step() { echo "=== [+$(( $(date +%s) - t0 ))s] $*"; }

step "CRT table"
python3 "$ROOT/scripts/gen_crt_table.py" "$ROOT/config/crt_native.txt" "$OUT/gen/crt_table.inc"
# the import calls SecuROM redirected, for src/host/retail_exe.c
awk '!/^#/ && NF == 4 { printf "{ %s, %s, \"%s\" },\n", $1, $3, $4 }' "$ROOT/config/securom_imports.txt" > "$OUT/gen/securom_sites.inc"

step "$TARGET: lifted code ($(ls "$GEN"/*.c | wc -l) files, $GUEST_OPT, $JOBS jobs)"
compile_guest() {
  local c="$1" o="$OUT/guest/$(basename "${1%.c}").o"
  if [ ! -f "$o" ] || [ "$c" -nt "$o" ]; then
    s=$(date +%s)
    $CC $GUEST_OPT -g0 -w $COMMON -c "$c" -o "$o.tmp" && mv "$o.tmp" "$o"
    echo "  $(basename "$c") $(( $(date +%s) - s ))s"
  fi
}
export -f compile_guest; export OUT GUEST_OPT COMMON CC
ls "$GEN"/*.c | xargs -P "$JOBS" -I{} bash -c 'compile_guest {}'

step "runtime (win32hle, native CRT, host)"
RTF="$RT_OPT -g -Wall -Wno-unused-function -Wno-unused-but-set-variable $COMMON -I$ROOT/src/win32hle -I$ROOT/src/crt -I$ROOT/src/d3d8 -I$ROOT/src/shims -I$OUT/gen"
# Bink movies: decoded with the minimal ffmpeg of scripts/setup_ffmpeg.sh <host|aarch64>, skipped otherwise.
FF="$ROOT/work/ffmpeg/$([ "$TARGET" = r36s ] && echo aarch64 || echo host)"
FFLIBS=""
if [ -f "$FF/lib/libavcodec.a" ]; then
  RTF="$RTF -DHLE_WITH_FFMPEG -I$FF/include"
  FFLIBS="$FF/lib/libavformat.a $FF/lib/libavcodec.a $FF/lib/libswresample.a $FF/lib/libavutil.a"
else
  echo "  (no $FF: Bink movies without a decoder; see scripts/setup_ffmpeg.sh)"
fi
for c in $(ls "$ROOT"/src/win32hle/*.c | grep -v _selftest.c); do
  $CC $RTF -include "$ROOT/src/win32hle/compat_35548b8.h" $SDLCF -c "$c" -o "$OUT/rt/w32_$(basename "${c%.c}").o"
done
for c in "$ROOT"/src/crt/*.c "$ROOT"/src/d3d8/*.c "$ROOT"/src/shims/*.c "$ROOT"/src/host/*.c; do
  $CC $RTF -include "$ROOT/src/win32hle/compat_35548b8.h" $SDLCF -c "$c" -o "$OUT/rt/$(basename "${c%.c}").o"
done

step "link"
$CC -rdynamic -o "$OUT/punisher" "$OUT"/guest/*.o "$OUT"/rt/*.o $FFLIBS $SDL -lpthread -lm 2> "$OUT/link.log" || {
  echo "LINK FAILED: missing symbols:"; grep -o "undefined reference to \`[^']*'" "$OUT/link.log" | sort | uniq -c | sort -rn | head -40; exit 1; }
step "done: $OUT/punisher ($(du -h "$OUT/punisher" | cut -f1))"
