# 0016. SPI bus locking by drivers

- Status: Accepted
- Date: 2026-12-01

## Context

Several devices can share one SPI controller. Many drivers don't send their transfers through the Tactility SPI controller, but use ESP-IDF's own SPI drivers. Display and touch drivers use the `esp_lcd` SPI panel IO, and the SD card uses ESP-IDF's `sdspi` host, which only gets the SPI host and the chip select pin from the controller. The controller can't serialize transfers that bypass it, and the generic device-type wrappers in the kernel can't know which calls touch the bus.

## Decision

A driver whose device sits on a shared SPI controller brackets its own bus access with `spi_controller_lock()` and `spi_controller_unlock()`, or the `_bus_of()` variants for a direct child. It locks at the level of the logical operation, not per primitive.

## Consequences

- Only the driver knows which of its calls use the bus, so locking is correct and coarse enough to be cheap.
- Every new driver on a shared bus must remember to lock.
