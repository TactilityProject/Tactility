# 0021. GPS receivers are configured once

- Status: Accepted
- Date: 2026-12-05

## Context

GPS apps start the GPS device when they open and stop it when they close. The previous driver detected and configured the receiver on every start, with fixed waits between the commands. On a u-blox M10 (e.g. T-Deck Plus) that took about 10 seconds each time an app opened, while the receiver was always powered and kept its configuration.

Receivers come in three kinds: built in with a known model and always powered, built in with a known model and a power switch, and added by the user on a port (`model = GPS_MODEL_UNKNOWN`), where they can be unplugged or swapped.

The previous driver was ported from Meshtastic under GPL v3.0. Its replacement had to be Apache-2.0, so it was written from the vendors' public protocol documents without looking at other GPS driver code.

## Decision

- `Drivers/gps-uart-module` keeps state for each device: the detected model and whether the receiver is configured. The state survives stopping and starting, and is freed when the device is removed (`DEVICE_EVENT_REMOVED`).
- A start with a configured receiver only opens the UART. Otherwise the driver reads the receiver's settings back first (e.g. UBX-CFG-VALGET) and configures it only when they differ.
- Commands wait for the receiver's acknowledgement with a timeout. Fixed waits are only allowed where the protocol requires them.
- When a known or remembered model doesn't respond, the driver falls back to detection: it waits for valid NMEA, then identifies the receiver (UBX-MON-VER for u-blox). Receivers that it can't configure are used as plain NMEA.
- The configuration is cleared when the receiver goes silent, and code that switches off a receiver's power calls `gps_uart_mark_unconfigured()`.
- A receiver without a model in its configuration (`GPS_MODEL_UNKNOWN`, e.g. added by the user) can be swapped while the device is stopped. The driver identifies it again on every start and only reuses the remembered configuration when the same model answers. Receivers with a model in their configuration keep the fast start.
- GPS driver code is written from vendor documentation. Code from GPL projects (e.g. Meshtastic, gpsd, Linux) isn't used.

## Consequences

- Opening a GPS app takes about a second when the receiver was configured before, also after the ESP32 restarts while the receiver stays powered.
- A model gets configuration only when it is implemented from its vendor's documentation (currently u-blox 6 to 10). Other models work with their default NMEA output.
- Power control for a GPS must call `gps_uart_mark_unconfigured()` when it cuts the power.
