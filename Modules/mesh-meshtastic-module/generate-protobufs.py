#!/usr/bin/env python3
"""
Generates the C code of the Meshtastic protobufs (Libraries/meshtastic-protobufs) with nanopb (Libraries/nanopb)
into generated/. Run it after the protobufs or nanopb submodule moved, and commit the result.

Requires: pip install protobuf grpcio-tools
"""
import glob
import os
import shutil
import subprocess
import sys

MODULE_DIR = os.path.dirname(os.path.abspath(__file__))
ROOT_DIR = os.path.abspath(os.path.join(MODULE_DIR, "..", ".."))
PROTOBUFS_DIR = os.path.join(ROOT_DIR, "Libraries", "meshtastic-protobufs")
GENERATOR = os.path.join(ROOT_DIR, "Libraries", "nanopb", "generator", "nanopb_generator.py")
OUTPUT_DIR = os.path.join(MODULE_DIR, "generated")
# The storage formats of the Meshtastic firmware, which need C++ and aren't sent over the air
EXCLUDED = {"deviceonly.proto", "deviceonly_legacy.proto"}


def main():
    protos = sorted(path for path in glob.glob(os.path.join(PROTOBUFS_DIR, "meshtastic", "*.proto")) if os.path.basename(path) not in EXCLUDED)
    if not protos:
        sys.exit(f"No .proto files in {PROTOBUFS_DIR}: are the submodules checked out?")
    shutil.rmtree(OUTPUT_DIR, ignore_errors=True)
    os.makedirs(OUTPUT_DIR)
    command = [
        sys.executable, GENERATOR,
        f"-I{PROTOBUFS_DIR}",
        f"--output-dir={OUTPUT_DIR}",
    ] + [os.path.relpath(proto, PROTOBUFS_DIR) for proto in protos]
    subprocess.run(command, cwd=PROTOBUFS_DIR, check=True)


if __name__ == "__main__":
    main()
