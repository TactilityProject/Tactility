#!/bin/sh

#
# Usage: build-image.sh <engine> <architecture> <image>
# Example: build-image.sh podman aarch64 tactility-linux-aarch64
# Description: Builds the container image that builds for 64-bit Linux, for the architecture aarch64 or x86_64.
#     It builds the sysroot of the target as the image <image>-sysroot first. The engine is podman or docker.
#

set -e

engine=$1
architecture=$2
image=$3
recipe_dir=$(cd "$(dirname "$0")" && pwd)

case "$architecture" in
    aarch64)
        debian_architecture=arm64
        build_arguments="--build-arg DEBIAN_ARCH=arm64 --build-arg TRIPLET=aarch64-linux-gnu --build-arg COMPILER_PACKAGE=g++-aarch64-linux-gnu"
        ;;
    x86_64)
        debian_architecture=amd64
        build_arguments="--build-arg DEBIAN_ARCH=amd64 --build-arg TRIPLET=x86_64-linux-gnu --build-arg COMPILER_PACKAGE=g++"
        ;;
    *)
        echo "Unsupported architecture: $architecture"
        exit 1
        ;;
esac

# The libraries of the target architecture. The platform is a command line option, as older engines ignore it in a Containerfile.
# shellcheck disable=SC2086
"$engine" build --platform "linux/$debian_architecture" $build_arguments \
    -f "$recipe_dir/Containerfile.sysroot" -t "$image-sysroot" "$recipe_dir"

# The sysroot goes in the build context of the compiler image, which runs on the host. An image of another
# architecture than the host's can't be the base of that image, so its files are copied.
context=$(mktemp -d)
container=$("$engine" create --platform "linux/$debian_architecture" "$image-sysroot")
trap '"$engine" rm "$container" > /dev/null; rm -rf "$context"' EXIT
mkdir "$context/sysroot"
"$engine" cp "$container:/out/." "$context/sysroot"
cp "$recipe_dir/Containerfile" "$recipe_dir/isoc23_compat.c" "$context/"

# shellcheck disable=SC2086
"$engine" build $build_arguments -f "$context/Containerfile" -t "$image" "$context"
