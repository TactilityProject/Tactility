# 0041. The boot continues when a device fails to start

- Status: Proposed
- Date: 2026-12-22

## Context

Devices start in the order of the devicetree. When a device without a `probe()` failed to start, `kernel_init()` failed, so a broken sensor could stop the boot. A device that depends on a later one could only be fixed by changing the order in the `.dts` file. The kernel polled all devices with a `probe()`, also those whose driver is told about changes by the operating system or the hardware.

Alternatives considered:

- A devicetree property that marks the devices the system can't run without. Every board would have to choose them, and stopping the boot leaves the user without a way to see what is wrong.
- Dependencies between devices in the devicetree, used to sort them. The compiler would have to know every kind of dependency, and drivers can already tell at runtime what they miss.

## Decision

As in Zephyr, no device is essential to the kernel. A device that fails to start is logged and stays not ready, and the boot continues. Code that needs a device checks `device_is_ready()`, or looks it up with `device_get_first_active_by_type()`, and handles its absence.

A driver that needs a device that hasn't started returns `ERROR_PROBE_DEFER` from `start_device()`. The kernel tries it again after another device started, and logs the devices that still wait at the end of the boot. `device_get_start_error()` returns the result of the last start.

A driver with a `probe()` that can detect changes itself implements the optional `watch` of `struct Driver` and reports them with `device_hotplug_notify()`. The kernel doesn't poll its devices, and the result of the probe takes effect without debouncing. Other devices with a `probe()` are polled.

## Consequences

- A board with broken hardware boots with what works. The About tab of System Info lists the devices that failed or still wait.
- The system can run without a display, storage or radio, so the code that uses these must handle that.
- The order in the `.dts` file matters less: a driver that returns `ERROR_PROBE_DEFER` can come before the device it needs. In a circular dependency, all devices keep waiting and the boot still continues.
- A device without a `probe()` that fails with another error isn't tried again until it is registered again, in practice after a restart.
- A devicetree device that can't be constructed or added, or a module that fails to start, still stops the boot.
