#!/usr/bin/env python3
"""
Prints the version, release channel and tag of a CI build as GITHUB_OUTPUT lines (see ADR 0023).

version.txt holds the version of the next stable release (e.g. 0.8.0), without a suffix. The build of a branch gets:

- stable: 0.8.0, tagged v0.8.0
- beta: 0.8.0-beta.N, tagged v0.8.0-beta.N, where N is one more than the highest existing beta tag of the version
- main: 0.8.0-dev
- anything else (pull requests, published to the snapshot channel): 0.8.0-snapshot

It also prints:

- the source of the build, which the firmware shows: main, beta, stable or pr/<number> for pull requests
- the app catalog that the firmware reads: develop, beta or stable. A pull request into beta or stable gets the catalog of that
  branch, everything else that isn't built from beta or stable gets develop.

Fails when version.txt has a suffix, or when its version already has a release tag: version.txt is bumped after a release.

Usage: ci-version.py <event name> <ref> [target branch of the pull request]
The tags are read from the remote "origin".
"""

import re
import subprocess
import sys

VERSION_PATTERN = re.compile(r"^\d+\.\d+\.\d+$")


def read_version():
    with open("version.txt", "r", encoding="utf-8") as file:
        return file.read().strip()


def read_tags():
    output = subprocess.run(["git", "ls-remote", "--tags", "--refs", "origin", "v*"], check=True, capture_output=True, text=True).stdout
    return {line.split("refs/tags/", 1)[1] for line in output.splitlines() if "refs/tags/" in line}


def next_beta_number(version, tags):
    pattern = re.compile(rf"^v{re.escape(version)}-beta\.(\d+)$")
    numbers = [int(match.group(1)) for match in map(pattern.match, tags) if match]
    return max(numbers, default=0) + 1


def main():
    if len(sys.argv) not in (3, 4):
        print("Usage: ci-version.py <event name> <ref> [target branch of the pull request]", file=sys.stderr)
        sys.exit(1)
    event_name, ref = sys.argv[1], sys.argv[2]
    target_branch = sys.argv[3] if len(sys.argv) == 4 else ""

    version = read_version()
    if not VERSION_PATTERN.match(version):
        print(f"::error::version.txt holds {version}, expected a version without a suffix (e.g. 1.2.3)", file=sys.stderr)
        sys.exit(1)

    tags = read_tags()
    if f"v{version}" in tags:
        print(f"::error::v{version} is already released: increase the version in version.txt", file=sys.stderr)
        sys.exit(1)

    tag = ""
    pull_request = re.match(r"^refs/pull/(\d+)/", ref)
    source = f"pr/{pull_request.group(1)}" if pull_request else "local"
    if event_name == "push" and ref == "refs/heads/stable":
        channel = "stable"
        source = "stable"
        build_version = version
        tag = f"v{version}"
    elif event_name == "push" and ref == "refs/heads/beta":
        channel = "beta"
        source = "beta"
        build_version = f"{version}-beta.{next_beta_number(version, tags)}"
        tag = f"v{build_version}"
    elif event_name == "push" and ref == "refs/heads/main":
        channel = "develop"
        source = "main"
        build_version = f"{version}-dev"
    else:
        channel = "snapshot"
        build_version = f"{version}-snapshot"

    if channel == "snapshot":
        catalog = target_branch if target_branch in ("beta", "stable") else "develop"
    else:
        catalog = channel

    print(f"version={build_version}")
    print(f"channel={channel}")
    print(f"tag={tag}")
    print(f"source={source}")
    print(f"catalog={catalog}")


if __name__ == "__main__":
    main()
