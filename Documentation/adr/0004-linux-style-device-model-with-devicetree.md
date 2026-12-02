# 0004. Linux-style device model with devicetree

- Status: Accepted
- Date: 2026-12-01

## Context

Supporting many boards with per-board C init code would duplicate drivers and wiring logic for every board.

## Decision

Hardware is described with a Linux-inspired model of modules, drivers and devices:

- Drivers bind to devices through `compatible` strings.
- Each board describes its hardware in a `.dts` file in `Devices/<id>/`.
- A custom devicetree compiler (`Buildscripts/DevicetreeCompiler/`) generates C code from the `.dts` files.
- Devices are discoverable by category through `DeviceType`.

## Consequences

- A driver is written once and reused by many boards. A new board is mostly data.
- Adds a build step and a custom compiler to maintain.
- Contributors need to know the devicetree concepts and the YAML bindings.
