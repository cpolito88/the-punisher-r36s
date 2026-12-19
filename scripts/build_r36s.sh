#!/bin/bash
# Builds the aarch64 binary for the R36S: scripts/build_host.sh with TARGET=r36s (see there). Runs in the container:
#   docker run --rm --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:/src" -w /src punisher-build scripts/build_r36s.sh
# Output: build/r36s/punisher. For the Bink movies run scripts/setup_ffmpeg.sh aarch64 first.
TARGET=r36s exec "$(dirname "$0")/build_host.sh" "$@"
