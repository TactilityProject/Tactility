# 0020. Trusted root certificates in the repository

- Status: Accepted
- Date: 2026-12-05

## Context

HTTPS connections on ESP32 verify servers with the certificate bundle in the firmware. ESP-IDF ships a copy of the Mozilla root certificates, which only changes with ESP-IDF releases, so the firmware can't follow changes to Mozilla's list when they matter (e.g. for the web browser).

Mozilla removes roots it no longer trusts for TLS. Firefox still accepts certificates that these roots issued before a cut-off date, while curl's extract of the list drops them completely.

## Decision

- ESP32 firmware trusts the roots in `Data/system_sources/certificates/cacert.pem` only (`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_NONE` with `CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE_PATH`).
- The file is curl's extract of the Mozilla root certificates (https://curl.se/docs/caextract.html), unchanged. `Buildscripts/update-ca-bundle.py` updates it and verifies it against curl's published SHA-256 checksum. Updates are reviewed as a diff before they are committed.
- No roots are added beyond curl's list: Mozilla's current trust decisions apply.
- Cross-signed chains are verified (`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY`).
- The simulator uses the certificates of the operating system.

## Consequences

- The project decides when the trusted roots change, independent of ESP-IDF releases.
- Sites with certificates from roots that Mozilla removed fail to verify on the device, while Firefox may still accept them until they expire.
- The bundle has to be updated regularly, like any other dependency.
