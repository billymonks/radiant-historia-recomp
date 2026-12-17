#!/usr/bin/env bash
# Runs a command in the Dreamcast toolchain container, with the repository mounted at /src.
#   port/dc/dc.sh                       make -f port/dc/Makefile cdi
#   port/dc/dc.sh bash
# Image: RHDC_IMAGE, else rhdc-toolchain (port/dc/docker/toolchain).
set -euo pipefail

repo="$(cd "$(dirname "$0")/../.." && pwd)"
[ $# -eq 0 ] && set -- make -f port/dc/Makefile -j16 cdi

image="${RHDC_IMAGE:-rhdc-toolchain}"
tty=()
[ -t 0 ] && tty=(-it)
code=0
docker run --rm --pull=never ${tty[@]+"${tty[@]}"} -v "$repo:/src" -w /src "$image" \
    bash -c "source /opt/toolchains/dc/kos/environ.sh && $*" || code=$?
if [ $code -eq 125 ]; then # the container did not start
    echo "Docker is not running, or there is no toolchain image: docker build -t rhdc-toolchain port/dc/docker/toolchain" >&2
fi
exit $code
