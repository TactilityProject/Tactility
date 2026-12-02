# 0001. Per-device gamma curve for T-Deck and T-Deck Plus

- Status: Accepted
- Date: 2026-12-01

## Context

The T-Deck and T-Deck Plus use the same display controller, but the panels behave differently with the same gamma curve:

- T-Deck with gamma curve 0 has proper contrast and no image retention.
- T-Deck Plus with gamma curve 0 has image retention and looks overly whitened.
- T-Deck Plus with gamma curve 2 looks acceptable and has no image retention.

This was observed on one unit of each device. Other hardware revisions may behave differently.

## Decision

Set the gamma curve per device in its devicetree file through the `gamma-curve` property:

- `Devices/lilygo-tdeck`: curve 0.
- `Devices/lilygo-tdeck-plus`: curve 2.

The two devices do not share a display configuration.

## Consequences

- Both devices look correct on the tested hardware, and the Plus no longer suffers from image retention.
- The curve is a hardware-specific tuning value. A unit with a different panel revision may need another value, which is a one-line change in that device's `.dts`.
- The choice rests on a sample of one unit per device and visual judgement, not on measurements.
