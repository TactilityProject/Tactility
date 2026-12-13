#!/usr/bin/env python3
"""
Turns the downloaded artifacts of a build into the files of its GitHub release.

Every artifact is a folder named after it (as actions/download-artifact and gh run download make them):

- Tactility-<device>.bin holds one file, which is published as it is.
- LinuxDesktop-<arch> holds a tarball, which is published as it is, and the build info of the CDN.
- all-artifacts, tt and TactilityTools are left out: they are published elsewhere.
- Every other artifact is zipped as <name>.zip, with its content at the root of the zip.

Usage: package-release-assets.py <artifacts folder> <output folder>
"""

import sys
import zipfile
from pathlib import Path

SKIPPED = {"all-artifacts", "tt", "TactilityTools"}


def single_file(folder, pattern="*"):
    files = [path for path in folder.rglob(pattern) if path.is_file()]
    return files[0] if len(files) == 1 else None


def is_executable(file_name):
    return file_name == "Tactility" or file_name.endswith(".sh")


def zip_folder(folder, target):
    """Artifacts of GitHub drop file permissions, so the executables are marked again"""
    with zipfile.ZipFile(target, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for path in sorted(folder.rglob("*")):
            if path.is_file():
                info = zipfile.ZipInfo.from_file(path, path.relative_to(folder))
                info.compress_type = zipfile.ZIP_DEFLATED
                info.external_attr = (0o755 if is_executable(path.name) else 0o644) << 16
                archive.writestr(info, path.read_bytes())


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
        file = None
        if name.endswith(".bin"):
            file = single_file(folder)
        elif name.startswith("LinuxDesktop-"):
            file = single_file(folder, "*.tar.gz")
        if file is not None:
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
