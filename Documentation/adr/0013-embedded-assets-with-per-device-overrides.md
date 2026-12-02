# 0013. Embedded assets with per-device overrides

- Status: Accepted
- Date: 2026-12-01

## Context

Assets such as icons and logos must be available without a mounted partition or SD card.

## Decision

`Data/system/` is embedded in the firmware as generated C byte arrays (`generated_assets.h`, see `Buildscripts/generate-assets.py`). A device overrides a file by placing one at the same relative path in `Devices/<id>/system/`.

## Consequences

- Assets are always available and boards can customise them without code changes.
- Assets increase the firmware size.
