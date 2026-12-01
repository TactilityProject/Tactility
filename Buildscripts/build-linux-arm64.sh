#!/bin/sh

#
# Usage: build-linux-arm64.sh [device] [build_dir] [targets...]
# Example: build-linux-arm64.sh linux-desktop build-linux-arm64 Tactility
# Description: Cross-compiles a POSIX device for 64-bit ARM Linux in a container (podman or docker).
#     The targets default to Tactility.
#

set -e

device=${1:-linux-desktop}
build_dir=${2:-build-linux-arm64}
if [ $# -ge 2 ]; then shift 2; else shift $#; fi
targets=${*:-Tactility}
image=tactility-linux-arm64

if command -v podman > /dev/null; then
    engine=podman
elif command -v docker > /dev/null; then
    engine=docker
else
    echo "podman or docker is required"
    exit 1
fi

repo_root=$(cd "$(dirname "$0")/.." && pwd)

$engine build -t "$image" "$repo_root/Buildscripts/linux-arm64"

# :Z relabels the folder for SELinux hosts. The build runs as the host user, so the files it writes stay theirs.
$engine run --rm \
    -v "$repo_root:/src:Z" -w /src \
    --user "$(id -u):$(id -g)" $( [ "$engine" = podman ] && echo --userns=keep-id ) \
    -e HOME=/tmp \
    "$image" \
    sh -c "cmake -B '$build_dir' -G Ninja -DTT_POSIX_DEVICE='$device' -DCMAKE_TOOLCHAIN_FILE=Buildscripts/linux-arm64/toolchain.cmake && ninja -C '$build_dir' $targets"
