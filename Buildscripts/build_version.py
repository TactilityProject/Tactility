#!/usr/bin/env python3
"""
The version, source and app catalog of a build (see ADR 0023).

CI writes them to build-version.txt, build-source.txt and build-catalog.txt (see Buildscripts/ci-version.py).
Without them, the build is a local build: the version of version.txt with -snapshot, from source "local", with the catalog of the
branch that the git branch started from. Buildscripts/version.cmake follows the same rule for the version of the firmware.
A local SDK has the suffix -dev, which tt adds to the SDK version of a project.

Run as a script, it prints the version of the build without a newline, for shell scripts. With --sdk it prints the version of the SDK.
"""

import os
import subprocess
import sys

ROOT_PATH = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))


def _read_text(path):
    try:
        with open(path, "r", encoding="utf-8") as file:
            return file.read().strip()
    except OSError:
        return None


def _read_version(root_path, local_suffix):
    version = _read_text(os.path.join(root_path, "build-version.txt"))
    if version is not None:
        return version
    base_version = _read_text(os.path.join(root_path, "version.txt"))
    if base_version is None:
        print(f"version.txt not found in {root_path}", file=sys.stderr)
        sys.exit(1)
    return base_version + local_suffix


def read_build_version(root_path=ROOT_PATH):
    return _read_version(root_path, "-snapshot")


def read_sdk_version(root_path=ROOT_PATH):
    return _read_version(root_path, "-dev")


def read_build_source(root_path=ROOT_PATH):
    return _read_text(os.path.join(root_path, "build-source.txt")) or "local"


def _git(root_path, *arguments):
    try:
        return subprocess.check_output(["git", *arguments], cwd=root_path, stderr=subprocess.DEVNULL, text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        return ""


def _find_parent_branch(root_path):
    """Returns main, beta or stable: the one that the current git branch started from, or main when it's unknown.
    Only first parents count, because a merge of beta into main makes the commits of beta part of main too."""
    current = _git(root_path, "branch", "--show-current")
    if current in ("beta", "stable"):
        return current
    commits = {branch: set(_git(root_path, "rev-list", "--first-parent", f"refs/remotes/origin/{branch}").split()) for branch in ("main", "beta", "stable")}
    for commit in _git(root_path, "rev-list", "--first-parent", "HEAD").split():
        for branch, branch_commits in commits.items():
            if commit in branch_commits:
                return branch
    return "main"


def read_build_catalog(root_path=ROOT_PATH):
    """The app catalog that the firmware reads: develop, beta or stable"""
    catalog = _read_text(os.path.join(root_path, "build-catalog.txt"))
    if catalog:
        return catalog
    parent = _find_parent_branch(root_path)
    return "develop" if parent == "main" else parent


if __name__ == "__main__":
    sys.stdout.write(read_sdk_version() if "--sdk" in sys.argv[1:] else read_build_version())
