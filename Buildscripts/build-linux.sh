#!/bin/sh

#
# Usage: build-linux.sh [architecture] [device] [build_dir] [targets...]
# Example: build-linux.sh aarch64 linux-desktop build-linux-aarch64 Tactility
# Description: Builds a POSIX device for 64-bit Linux in a container (podman or docker), so the binary
#     runs on Debian bookworm and newer. The architecture is aarch64 (default) or x86_64.
#     The targets default to Tactility.
#

set -e

architecture=${1:-aarch64}
device=${2:-linux-desktop}
build_dir=${3:-build-linux-$architecture}
if [ $# -ge 3 ]; then shift 3; else shift $#; fi
targets=${*:-Tactility}

case "$architecture" in
    aarch64)
        build_arguments="--build-arg DEBIAN_ARCH=arm64 --build-arg TRIPLET=aarch64-linux-gnu --build-arg COMPILER_PACKAGE=g++-aarch64-linux-gnu"
        ;;
    x86_64)
        build_arguments="--build-arg DEBIAN_ARCH=amd64 --build-arg TRIPLET=x86_64-linux-gnu --build-arg COMPILER_PACKAGE=g++"
        ;;
    *)
        echo "Unsupported architecture: $architecture"
        exit 1
        ;;
esac
image=tactility-linux-$architecture

if command -v podman > /dev/null; then
    engine=podman
elif command -v docker > /dev/null; then
    engine=docker
else
    echo "podman or docker is required"
    exit 1
fi

repo_root=$(cd "$(dirname "$0")/.." && pwd)

# shellcheck disable=SC2086
$engine build $build_arguments -t "$image" "$repo_root/Buildscripts/linux"

# :Z relabels the folder for SELinux hosts. The build runs as the host user, so the files it writes stay theirs.
$engine run --rm \
    -v "$repo_root:/src:Z" -w /src \
    --user "$(id -u):$(id -g)" $( [ "$engine" = podman ] && echo --userns=keep-id ) \
    -e HOME=/tmp \
    "$image" \
    sh -c "cmake -B '$build_dir' -G Ninja -DTT_POSIX_DEVICE='$device' -DCMAKE_TOOLCHAIN_FILE=Buildscripts/linux/toolchain.cmake && ninja -C '$build_dir' $targets"
