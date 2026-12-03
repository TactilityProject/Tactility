# 0015. Generated sdkconfig per device

- Status: Accepted
- Date: 2026-12-01

## Context

Many devices share most ESP-IDF configuration and differ in chip, flash size, SPIRAM, fonts and similar settings.

## Decision

`device.py` reads `Devices/<id>/device.properties` and generates `sdkconfig`. No per-device `sdkconfig` is committed.

## Consequences

- One source of truth with shared defaults. A device lists only its differences.
- Running `device.py` overwrites `sdkconfig` in the project root.
