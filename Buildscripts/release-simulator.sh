#!/bin/sh

#
# Usage: release-simulator.sh [builddir] [target_path]
# Example: release-simulator.sh buildsim release/Simulator-linux-amd64
# Description: Releases the current simulator build files in the specified folder.
#

build_path=$1
target_path=$2

mkdir -p "$target_path"

python3 Buildscripts/build_version.py > "$target_path/version.txt"
cp "$build_path/Tactility/Tactility" "$target_path/"
mkdir -p "$target_path/data"
