#!/bin/bash
# Builds the R36S release zip from the current commit and, with --publish, a GitHub release with it.
# Usage (on the host, Docker for the build): scripts/release.sh <version, e.g. v0.1.0> [--publish]
#
# The zip holds the port only: launcher, binary, pad mapping, libs/, README.txt and licenses/. No pun.exe and no
# other game file: players copy pun.exe and dvd_pc/ from their own installation (README.txt).
# Needs work/punisher.analysis.exe, the lifted code (scripts/lift.sh) and the aarch64 FFmpeg
# (scripts/setup_ffmpeg.sh aarch64). The release also carries the FFmpeg source the binary was built from (LGPL).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
VER="${1:-}"; PUBLISH="${2:-}"
die() { echo "release: $*" >&2; exit 1; }
[[ "$VER" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "usage: scripts/release.sh vX.Y.Z [--publish]"
[ -z "$(git status --porcelain)" ] || die "uncommitted changes: a release is built from a commit"
FF_TAR=work/ffmpeg/ffmpeg-6.1.2.tar.xz
[ -f work/ffmpeg/aarch64/lib/libavcodec.a ] && [ -f "$FF_TAR" ] || die "no aarch64 FFmpeg: run scripts/setup_ffmpeg.sh aarch64"

run() { DOCKER_CONFIG="$(mktemp -d)" docker run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp -v "$ROOT:/src" -w /src punisher-build "$@"; }
run scripts/build_r36s.sh
run scripts/stage_r36s.sh

NAME="ThePunisher-R36S-$VER"
REL="$ROOT/work/release/$NAME"
rm -rf "$REL"
mkdir -p "$REL/punisher/licenses"
cp "work/r36s/ports/The Punisher.sh" "$REL/"
cp work/r36s/ports/punisher/punisher work/r36s/ports/punisher/punisher.gptk "$REL/punisher/"
cp -r work/r36s/ports/punisher/libs "$REL/punisher/"
sed "s/@VERSION@/$VER ($(git rev-parse --short HEAD))/" ports/r36s/punisher/README.txt > "$REL/punisher/README.txt"
cp LICENSE "$REL/punisher/licenses/the-punisher-r36s-MIT.txt"
cp THIRD_PARTY.md LICENSES/* "$REL/punisher/licenses/"
tar -xJOf "$FF_TAR" ffmpeg-6.1.2/COPYING.LGPLv2.1 > "$REL/punisher/licenses/ffmpeg-LGPL-2.1.txt"
run cat /opt/sysroot-arm64/usr/share/doc/libsdl2-ttf-2.0-0/copyright > "$REL/punisher/licenses/SDL2_ttf-copyright.txt"
chmod +x "$REL/The Punisher.sh" "$REL/punisher/punisher"

ZIP="$ROOT/work/release/$NAME.zip"
rm -f "$ZIP"
(cd "$REL" && zip -qr9 "$ZIP" .)
# nothing from the game may be in the zip
if unzip -Z1 "$ZIP" | grep -iE '\.(exe|dll|vpp|bik|tbl)$|dvd_pc/'; then die "game files in the zip"; fi
(cd work/release && sha256sum "$NAME.zip" > "$NAME.zip.sha256")
unzip -Z1 "$ZIP"; du -h "$ZIP"; cat "$ZIP.sha256"

[ "$PUBLISH" = "--publish" ] || { echo "built $ZIP (not published: add --publish)"; exit 0; }
git tag -a "$VER" -m "$NAME"
git push origin "$VER"
NOTES="$(mktemp)"
cat > "$NOTES" <<EOF
Ready-to-run port for the R36S and other RK3326 handhelds (ArkOS / dArkOS with PortMaster).

**Install**
1. Unzip \`$NAME.zip\` into the SD card's \`ports/\` folder: you get \`ports/The Punisher.sh\` and \`ports/punisher/\`.
2. From your own installation of the original game (retail v1.00, English), copy \`pun.exe\` and the \`dvd_pc/\` folder into \`ports/punisher/\`.
3. Start **The Punisher** from the Ports menu.

Full guide and troubleshooting in the [README](https://github.com/cpolito88/the-punisher-r36s#installing-on-the-handheld).

No game files are included. \`ffmpeg-6.1.2.tar.xz\` is the source of the FFmpeg libraries linked into the binary (LGPL 2.1+).
EOF
gh release create "$VER" "$ZIP" "$ZIP.sha256" "$FF_TAR" --title "The Punisher for R36S $VER" --notes-file "$NOTES"
rm -f "$NOTES"
