#!/usr/bin/env python3
"""
The version and source of a build (see ADR 0023).

CI writes them to build-version.txt and build-source.txt (see Buildscripts/ci-version.py).
Without them, the build is a local development build: the version of version.txt with -dev, from source "local".
Buildscripts/version.cmake follows the same rule for the firmware.

Run as a script, it prints the version of the build without a newline, for shell scripts.
"""

import os
import sys

ROOT_PATH = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))


def _read_text(path):
    try:
        with open(path, "r", encoding="utf-8") as file:
            return file.read().strip()
    except OSError:
        return None


def read_build_version(root_path=ROOT_PATH):
    version = _read_text(os.path.join(root_path, "build-version.txt"))
    if version is not None:
        return version
    base_version = _read_text(os.path.join(root_path, "version.txt"))
    if base_version is None:
        print(f"version.txt not found in {root_path}", file=sys.stderr)
        sys.exit(1)
    return f"{base_version}-dev"


def read_build_source(root_path=ROOT_PATH):
    return _read_text(os.path.join(root_path, "build-source.txt")) or "local"


if __name__ == "__main__":
    sys.stdout.write(read_build_version())
