# 0011. Density-independent layout

- Status: Accepted
- Date: 2026-12-01

## Context

Displays range from small (about 2", 170x320, and 384x168 with the shortest side) to tablet size (7" or larger, up to 1280x720), in vertical and horizontal orientation.

## Decision

User interfaces scale across that range. Margins and padding are set in density-independent pixels with `LV_DPX()`, never in raw pixels.

## Consequences

- One UI works on all supported displays.
- Layouts must be checked on small and large displays and in both orientations.
