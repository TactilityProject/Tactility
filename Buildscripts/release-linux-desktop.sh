#!/bin/sh

#
# Usage: release-linux-desktop.sh [builddir] [target_path]
# Example: release-linux-desktop.sh build-linux-aarch64 release/Tactility-linux-desktop-aarch64
# Description: Releases the linux-desktop build files in the specified folder.
#

set -e

build_path=$1
target_path=$2

mkdir -p "$target_path/data"

python3 Buildscripts/build_version.py > "$target_path/version.txt"
cp "$build_path/Tactility/Tactility" "$target_path/"
cp Devices/linux-desktop/install/install.sh "$target_path/"
cp Data/system_sources/app/Boot/logo.png "$target_path/icon.png"
