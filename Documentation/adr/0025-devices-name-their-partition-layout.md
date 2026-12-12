# 0025. Devices name their partition layout

- Status: Accepted
- Date: 2026-12-10

## Context

`device.py` chose the partition table from `storage.path`: `/data` meant a table with an internal FAT `data` partition, anything else a table without one. The build created a FAT image when the root path was `/data`.

A path doesn't describe the layout. The ESP-Mosaico mounts its SPI NAND at `/data`, so it got a table with an unused internal `data` partition and a factory app partition, and no OTA. A path also can't express several internal partitions, or whether there is room for OTA.

## Decision

Each device names its partition layout with `hardware.partitionLayout` in `device.properties`, or gets `app` when the property is absent. `device.py` uses `partitions-<flash size>mb-<layout>.csv` from the repository root, and fails when the file doesn't exist. `storage.path` doesn't influence the partition table.

The layouts are:

- `app`: app partitions only. `ota_0` and `ota_1` when the flash has room for them, a single `factory` partition otherwise (4 MB and 8 MB).
- `storage`: app partition(s) plus an internal FAT `data` partition.

A device-specific layout is a new CSV file with its own layout name.

OTA support is not configured: it follows from the table (an `ota_0` partition), at build time and at runtime.

The build creates an empty FAT image for every FAT partition of the table. The devicetree compiler fails when an enabled `espressif,esp32-flash-fatfs` node refers to a partition that isn't a FAT partition of the table, or when a FAT partition of the table has no such node.

## Consequences

- Only devices with internal storage or a device-specific layout set `hardware.partitionLayout`. The simulator and `linux-desktop` have no partition table.
- The mount path of internal storage can change without touching the partition table.
- A changed layout changes the layout id (the MD5 of the partition table), so the device needs one full flash. OTA can't change the partition table.
- Renaming a CSV file doesn't change the layout id.
