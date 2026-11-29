#!/usr/bin/env python3
"""
Fails the firmware build when libstdc++ links its locale, stream or floating point formatting code, which takes about 200 KiB.
It comes in through std::format, std::stringstream, std::ifstream/std::ofstream, <iostream>, <regex>, std::locale and
std::to_chars/std::from_chars for floating point numbers. Use snprintf or tt::string::format() (<tactility/string/Format.hpp>)
and the C file functions instead.

Usage: check-libstdcxx.py <linker map file>

The map lists every archive member that was linked, with the object and the symbol that needed it, so the error names the
code to change.
"""
import re
import sys

FORBIDDEN_MEMBERS = re.compile(
    r"^(floating_to_chars|floating_from_chars"
    r"|.*locale.*|.*facets.*|codecvt.*"
    r"|.*sstream.*|.*[io]stream.*|.*fstream.*|ios.*|globals_io|string-io-inst"
    r"|.*regex.*)\.o$"
)

ARCHIVE_MEMBER = re.compile(r"libstdc\+\+\.a\(([^)]+)\)\s*$")
REFERENCE = re.compile(r"^\s+(\S+)\s+\((\S+)\)\s*$")


def find_forbidden_members(map_path: str) -> list:
    """@return (member, object that needed it, symbol) of each forbidden member of libstdc++"""
    found = []
    with open(map_path, "r", encoding="utf-8", errors="replace") as file:
        lines = file.readlines()
    for index, line in enumerate(lines):
        if not line.strip() or line.startswith(" "):
            continue
        member = ARCHIVE_MEMBER.search(line)
        if member is None or FORBIDDEN_MEMBERS.match(member.group(1)) is None:
            continue
        reference = REFERENCE.match(lines[index + 1]) if index + 1 < len(lines) else None
        if reference is None:
            continue
        needed_by = re.sub(r".*/libstdc\+\+\.a", "libstdc++.a", reference.group(1))
        found.append((member.group(1), needed_by, reference.group(2)))
    return found


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(1)
    found = find_forbidden_members(sys.argv[1])
    if not found:
        return
    print("ERROR: libstdc++ locale, stream or floating point formatting code is linked into the firmware (about 200 KiB):")
    for member, needed_by, symbol in found:
        print(f"  {member}, needed by {needed_by} ({symbol})")
    # A member that only other libstdc++ members need comes from one of the objects of the firmware that is listed too
    print("Use snprintf or tt::string::format() and the C file functions instead of std::format, streams, <regex> or std::locale.")
    sys.exit(1)


if __name__ == "__main__":
    main()
