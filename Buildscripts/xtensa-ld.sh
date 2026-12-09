#!/bin/bash
# Replaces the Xtensa linker (ld) of the ESP-IDF toolchain with a build that has faster literal placement.
# The firmware it links is byte-identical to the stock linker's, but an ESP32-S3 link takes ~5 s instead of ~110 s.
#
# Meant for the throwaway CI container (espressif/idf): it overwrites the toolchain's ld in place.
# Source: Espressif's binutils tag esp-2.45.0_20251204 with source.patch applied, built with build.sh (both on the CDN next
# to the binary). Upstream submission: https://github.com/espressif/binutils-gdb/pull/5
# Once an Espressif toolchain includes the change, delete this script and its call in .github/actions/build-firmware.
#
# Usage: Buildscripts/xtensa-ld.sh <target>
# Does nothing for non-Xtensa targets, when TT_XTENSA_LD=0, or when the toolchain is not the version the binary was built for.
set -euo pipefail

TOOLCHAIN_VERSION="esp-15.2.0_20251204"
LD_URL="https://cdn.tactilityproject.org/tools/xtensa-ld/${TOOLCHAIN_VERSION}/ld"
LD_SHA256="6f74d1d4ebb1a6be1ff0f54e8613f748c11c4c860bcd9545c49d354a94a4d07c"

target="${1:?target missing}"

case "$target" in
  esp32|esp32s2|esp32s3) ;;
  *) echo "xtensa-ld: $target is not an Xtensa target, keeping the stock linker"; exit 0 ;;
esac

if [ "${TT_XTENSA_LD:-1}" = "0" ]; then
  echo "xtensa-ld: disabled by TT_XTENSA_LD=0, keeping the stock linker"
  exit 0
fi

gcc_path="$(command -v xtensa-esp-elf-gcc || true)"
if [ -z "$gcc_path" ]; then
  echo "xtensa-ld: xtensa-esp-elf-gcc not found, keeping the stock linker"
  exit 0
fi
toolchain_dir="$(dirname "$(dirname "$(readlink -f "$gcc_path")")")"
if [ "$(basename "$toolchain_dir")" != "xtensa-esp-elf" ] || [ "$(basename "$(dirname "$toolchain_dir")")" != "$TOOLCHAIN_VERSION" ]; then
  echo "::warning::xtensa-ld: toolchain $toolchain_dir is not $TOOLCHAIN_VERSION, keeping the stock linker (update or remove Buildscripts/xtensa-ld.sh)"
  exit 0
fi

download="$(mktemp)"
trap 'rm -f "$download"' EXIT
curl -fsSL --retry 3 -o "$download" "$LD_URL"
echo "$LD_SHA256  $download" | sha256sum -c --quiet -

# bin/xtensa-esp-elf-ld, bin/xtensa-esp-elf-ld.bfd, xtensa-esp-elf/bin/ld and xtensa-esp-elf/bin/ld.bfd are usually hard links
# of one file. Overwrite each in place so that every name gets the new linker.
for name in bin/xtensa-esp-elf-ld bin/xtensa-esp-elf-ld.bfd xtensa-esp-elf/bin/ld xtensa-esp-elf/bin/ld.bfd; do
  path="$toolchain_dir/$name"
  if [ -e "$path" ]; then
    cp "$download" "$path"
    echo "$LD_SHA256  $path" | sha256sum -c --quiet -
  fi
done

"$toolchain_dir/xtensa-esp-elf/bin/ld" --version | head -n 1
echo "xtensa-ld: installed the faster linker in $toolchain_dir"
