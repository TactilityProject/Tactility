#!/usr/bin/env python3
"""
Turns the downloaded artifacts of a build into the files of its GitHub release.

Every artifact is a folder named after it (as actions/download-artifact and gh run download make them):

- Tactility-<device>.bin and LinuxDesktop-<arch> hold one file, which is published as it is.
- all-artifacts, tt and TactilityTools are left out: they are published elsewhere.
- Every other artifact is zipped as <name>.zip, with its content at the root of the zip.

Usage: package-release-assets.py <artifacts folder> <output folder>
"""

import sys
import zipfile
from pathlib import Path

SKIPPED = {"all-artifacts", "tt", "TactilityTools"}


def single_file(folder):
    files = [path for path in folder.rglob("*") if path.is_file()]
    return files[0] if len(files) == 1 else None


def zip_folder(folder, target):
    with zipfile.ZipFile(target, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for path in sorted(folder.rglob("*")):
            if path.is_file():
                archive.write(path, path.relative_to(folder))


def main():
    if len(sys.argv) != 3:
        print("Usage: package-release-assets.py <artifacts folder> <output folder>", file=sys.stderr)
        sys.exit(1)
    artifacts, output = Path(sys.argv[1]), Path(sys.argv[2])
    output.mkdir(parents=True, exist_ok=True)
    count = 0
    for folder in sorted(path for path in artifacts.iterdir() if path.is_dir()):
        name = folder.name
        if name in SKIPPED:
            continue
        file = single_file(folder)
        if file is not None and (name.endswith(".bin") or name.startswith("LinuxDesktop-")):
            target = output / (name if name.endswith(".bin") else file.name)
            target.write_bytes(file.read_bytes())
        else:
            target = output / f"{name}.zip"
            zip_folder(folder, target)
        print(target.name)
        count += 1
    if count == 0:
        print(f"No artifacts found in {artifacts}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
