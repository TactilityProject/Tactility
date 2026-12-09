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
# Does nothing for non-Xtensa targets, when TT_XTENSA_LD=0, or when the toolchain's linker is not binutils BINUTILS_VERSION.
# A toolchain other than TOOLCHAIN_VERSION with the same binutils version gets the linker too, with a warning: a newer Espressif
# build may contain linker fixes that this binary lacks, so the binary should be rebuilt for it.
# Before the swap, a test program is linked with the stock linker; after it, with the new one. If the new linker fails or its
# output differs, the stock linker is put back and the build continues with it.
set -euo pipefail

TOOLCHAIN_VERSION="esp-15.2.0_20251204"
BINUTILS_VERSION="2.45"
LD_URL="https://cdn.tactilityproject.org/tools/xtensa-ld/${TOOLCHAIN_VERSION}/ld"
LD_SHA256="6f74d1d4ebb1a6be1ff0f54e8613f748c11c4c860bcd9545c49d354a94a4d07c"
LD_NAMES="bin/xtensa-esp-elf-ld bin/xtensa-esp-elf-ld.bfd xtensa-esp-elf/bin/ld xtensa-esp-elf/bin/ld.bfd"

target="${1:?target missing}"

case "$target" in
  esp32|esp32s2|esp32s3) ;;
  *) echo "xtensa-ld: $target is not an Xtensa target, keeping the stock linker"; exit 0 ;;
esac

if [ "${TT_XTENSA_LD:-1}" = "0" ]; then
  echo "xtensa-ld: disabled by TT_XTENSA_LD=0, keeping the stock linker"
  exit 0
fi

gcc_path="$(command -v "xtensa-$target-elf-gcc" || true)"
if [ -z "$gcc_path" ]; then
  echo "::warning::xtensa-ld: xtensa-$target-elf-gcc not found, keeping the stock linker"
  exit 0
fi
toolchain_dir="$(dirname "$(dirname "$(readlink -f "$gcc_path")")")"
stock_ld="$toolchain_dir/xtensa-esp-elf/bin/ld"
if [ ! -x "$stock_ld" ]; then
  echo "::warning::xtensa-ld: $stock_ld not found, keeping the stock linker"
  exit 0
fi

# The version line is like "GNU ld (crosstool-NG esp-15.2.0_20251204) 2.45"
stock_version_line="$("$stock_ld" --version | head -n 1)"
stock_binutils="${stock_version_line##* }"
case "$stock_binutils" in
  "$BINUTILS_VERSION"|"$BINUTILS_VERSION".*) ;;
  *)
    echo "::warning::xtensa-ld: the toolchain's linker is binutils $stock_binutils, not $BINUTILS_VERSION, keeping the stock linker (update or remove Buildscripts/xtensa-ld.sh)"
    exit 0
    ;;
esac
toolchain_version="$(basename "$(dirname "$toolchain_dir")")"
if [ "$toolchain_version" != "$TOOLCHAIN_VERSION" ]; then
  echo "::warning::xtensa-ld: toolchain $toolchain_version is not $TOOLCHAIN_VERSION but has the same binutils version $stock_binutils: using the faster linker, but it may lack linker fixes of the newer toolchain (rebuild it for $toolchain_version)"
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

curl -fsSL --retry 3 -o "$work/ld" "$LD_URL"
echo "$LD_SHA256  $work/ld" | sha256sum -c --quiet -
cp "$stock_ld" "$work/ld.stock"

# A test program with literals, calls between sections and data, linked like ESP-IDF links (function sections, long calls)
cat > "$work/test.c" << 'EOF'
volatile unsigned int sink;
const unsigned int table[4] = { 0x12345678u, 0x9abcdef0u, 0x0badf00du, 0xfeedfaceu };
__attribute__((noinline)) unsigned int f1(unsigned int x) { return x * 0x01000193u + 0x811c9dc5u; }
__attribute__((noinline)) unsigned int f2(unsigned int x) { return f1(x) ^ 0xdeadbeefu ^ table[x & 3]; }
__attribute__((noinline)) unsigned int f3(unsigned int x) { return f2(x) + f1(x + 0x55aa55aau); }
int main(void) { sink = f3(sink) + f2(0x13579bdfu); return 0; }
EOF
"$gcc_path" -O2 -ffunction-sections -fdata-sections -mlongcalls -c "$work/test.c" -o "$work/test.o"
link_test() {
  "$gcc_path" -nostdlib -Wl,-e,main -Wl,--gc-sections "$work/test.o" -o "$1"
}
link_test "$work/stock.elf"

install_ld() {
  # These names are usually hard links of one file, but in a container they can separate when the first one is written,
  # so each name is written.
  for name in $LD_NAMES; do
    if [ -e "$toolchain_dir/$name" ]; then
      cp "$1" "$toolchain_dir/$name"
    fi
  done
}

install_ld "$work/ld"
if ! link_test "$work/new.elf" || ! cmp -s "$work/stock.elf" "$work/new.elf"; then
  install_ld "$work/ld.stock"
  echo "::warning::xtensa-ld: the faster linker failed the test link with toolchain $toolchain_version, keeping the stock linker"
  exit 0
fi
for name in $LD_NAMES; do
  if [ -e "$toolchain_dir/$name" ]; then
    echo "$LD_SHA256  $toolchain_dir/$name" | sha256sum -c --quiet -
  fi
done

"$stock_ld" --version | head -n 1
echo "xtensa-ld: installed the faster linker in $toolchain_dir"
