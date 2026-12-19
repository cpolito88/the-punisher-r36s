#!/bin/bash
# Builds a minimal static ffmpeg for the Bink movies (bink.c with HLE_WITH_FFMPEG): bink demuxer, bink and
# binkaudio decoders, libswresample. Runs in the punisher-build container:
#   docker run --rm --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:/src" -w /src punisher-build \
#     scripts/setup_ffmpeg.sh [host|aarch64]
# Source: ffmpeg 6.1.2 (LGPL 2.1+), downloaded to work/ffmpeg and checked against the SHA-256 below
# (tarball signed with the FFmpeg release key FCF9 86EA 15E6 E293 A564 4F10 B432 2F04 D676 58D8).
# Output: work/ffmpeg/<target>/{include,lib}. Nothing from ffmpeg is distributed with the port.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TARGET="${1:-host}"
VER=6.1.2
SHA256=3b624649725ecdc565c903ca6643d41f33bd49239922e45c9b1442c63dca4e38
DIR="$ROOT/work/ffmpeg"
TAR="$DIR/ffmpeg-$VER.tar.xz"
OUT="$DIR/$TARGET"
mkdir -p "$DIR"
[ -f "$TAR" ] || curl -sSfL -o "$TAR" "https://ffmpeg.org/releases/ffmpeg-$VER.tar.xz"
echo "$SHA256  $TAR" | sha256sum -c --quiet
SRC="$DIR/build-$TARGET"
rm -rf "$SRC"
mkdir -p "$SRC"
# Python instead of tar -J: the image has no xz-utils (tarfile reads xz through lzma)
python3 - "$TAR" "$SRC" <<'EOF'
import os, sys, tarfile
with tarfile.open(sys.argv[1]) as t:
    for m in t.getmembers():
        parts = m.name.split("/", 1)
        if len(parts) < 2 or not parts[1] or m.issym() or m.islnk() or ".." in parts[1].split("/"):
            continue
        m.name = parts[1]
        t.extract(m, sys.argv[2])
EOF
cd "$SRC"
case "$TARGET" in
  host)    CROSS=(--disable-x86asm) ;;
  aarch64) CROSS=(--enable-cross-compile --arch=aarch64 --target-os=linux --cross-prefix=aarch64-linux-gnu-) ;;
  *) echo "unknown target: $TARGET (host | aarch64)" >&2; exit 2 ;;
esac
./configure --prefix="$OUT" "${CROSS[@]}" --enable-static --disable-shared --enable-pic \
  --disable-programs --disable-doc --disable-network --disable-autodetect --disable-everything \
  --disable-avdevice --disable-avfilter --disable-swscale --disable-postproc \
  --enable-avformat --enable-avcodec --enable-swresample \
  --enable-demuxer=bink --enable-decoder=bink,binkaudio_rdft,binkaudio_dct --enable-protocol=file \
  > "$DIR/configure-$TARGET.log"
make -j"${JOBS:-4}" > "$DIR/make-$TARGET.log"
make install > /dev/null
cd "$ROOT"
rm -rf "$SRC"
ls -la "$OUT/lib"
