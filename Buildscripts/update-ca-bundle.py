#!/usr/bin/env python3
"""
Updates the root certificates that ESP32 firmware trusts (CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE_PATH).

Downloads curl's extract of the Mozilla root certificates and verifies it against the published SHA-256 checksum.
See https://curl.se/docs/caextract.html

Usage:
  update-ca-bundle.py          downloads the latest bundle
  update-ca-bundle.py --check  warns when the bundle is older than MAX_AGE_DAYS, without failing
"""

import datetime
import hashlib
import os
import re
import sys
import urllib.request

BUNDLE_URL = "https://curl.se/ca/cacert.pem"
CHECKSUM_URL = "https://curl.se/ca/cacert.pem.sha256"
TARGET_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "Data", "system_sources", "certificates", "cacert.pem")
# Mozilla changes its list of roots every few months
MAX_AGE_DAYS = 90
DATE_PATTERN = re.compile(r"^## Certificate data from Mozilla as of: (.+)$", re.MULTILINE)


def download(url: str) -> bytes:
    with urllib.request.urlopen(url, timeout=30) as response:
        return response.read()


def check_age() -> int:
    target = os.path.normpath(TARGET_PATH)
    with open(target, "r", encoding="utf-8") as file:
        match = DATE_PATTERN.search(file.read())
    if match is None:
        print(f"WARNING: {target} has no date of the Mozilla certificate data", file=sys.stderr)
        return 0
    # e.g. "Thu Dec  3 04:12:02 2026 GMT"
    date = datetime.datetime.strptime(" ".join(match.group(1).split()), "%a %b %d %H:%M:%S %Y %Z").replace(tzinfo=datetime.timezone.utc)
    age_days = (datetime.datetime.now(datetime.timezone.utc) - date).days
    if age_days > MAX_AGE_DAYS:
        print(f"WARNING: the trusted root certificates are {age_days} days old. Update them with Buildscripts/update-ca-bundle.py", file=sys.stderr)
    return 0


def main() -> int:
    if sys.argv[1:] == ["--check"]:
        return check_age()
    bundle = download(BUNDLE_URL)
    expected = download(CHECKSUM_URL).decode("ascii").split()[0].lower()
    actual = hashlib.sha256(bundle).hexdigest()
    if actual != expected:
        print(f"Checksum mismatch: expected {expected}, got {actual}", file=sys.stderr)
        return 1
    certificate_count = bundle.count(b"-----BEGIN CERTIFICATE-----")
    if certificate_count == 0:
        print("The bundle contains no certificates", file=sys.stderr)
        return 1

    target = os.path.normpath(TARGET_PATH)
    os.makedirs(os.path.dirname(target), exist_ok=True)
    with open(target, "wb") as file:
        file.write(bundle)
    print(f"Wrote {certificate_count} certificates to {target}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
