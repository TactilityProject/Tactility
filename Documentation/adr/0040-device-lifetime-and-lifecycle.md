# 0040. Device lifetime and lifecycle

- Status: Proposed
- Date: 2026-12-22

## Context

Devices can disappear while the system runs: USB and Bluetooth devices, radios that are turned off, and hardware that is unplugged. The device model (ADR 0004) had no complete rules for that:

- Code kept a `Device*` without holding a reference, so a device could be freed while it was in use.
- A driver could be stopped while another task was in one of its functions.
- The state of a device was spread over five flags and two recursive mutexes, and several functions read it without a lock.
- Hotplug started and stopped drivers in a software timer callback, so a slow driver delayed all software timers.
- Every transport allocated and freed its devices in its own way.

Alternatives considered:

- Handles from a `device_open()`, with a stop that waits until they are closed. Every caller would have to change, and one that keeps its handle open blocks the stop.
- Asynchronous `device_start()` and `device_stop()` on a worker task. A driver that starts child devices from its own start would wait for the task it runs on.
- Checking the type of the device in each function of a device type. Linux doesn't do this either: the caller passes a device of the right type.

## Decision

**References.** Callers hold a reference while they use a device, with `device_get()` and `device_put()`, or `tt::DeviceRef` in C++. The functions that look up a device return it with a reference. A device can't be destructed while a reference is held. A reference doesn't keep the device started.

**Calls into a driver.** The kernel counts the calls into the driver of a device. `device_stop()` refuses new calls and waits up to a second for those in progress, like `drm_dev_enter()` in Linux. Callers don't have to do anything for this. `device_stop()` also fails while a child device is running that the driver didn't create itself.

**States.** A device has one state: constructed, added, starting, started, stopping or removing. `device.h` documents the transitions and what each call returns in each state.

**Locking.** The lock of a device isn't recursive. `start_device()`, `stop_device()` and `probe()` run without it, so a driver can start and stop child devices from them. `device_for_each()` and its variants go over a snapshot that holds a reference to each device, and call the callback without locks.

**Tasks.** `device_start()` and `device_stop()` are synchronous and run on the task of the caller. Hotplug runs on the kernel worker (`<tactility/kernel_worker.h>`) instead of the timer task. The stack of the worker is in external RAM, so drivers hand work that accesses the internal flash to `file_ops` (ADR 0017).

**Allocation.** Devices that appear while the system runs are made with `device_create()`, which copies the name and the configuration. `device_destroy()` stops and removes the device, and the last `device_put()` frees it. A transport frees its own memory in a release function (`device_set_release()`). Devices from the devicetree stay static.

## Consequences

- A device that is unplugged during use causes an error in its user, not a crash.
- Stopping a device can fail. The caller keeps the device and tries again later. `device_destroy()` continues with the steps that are left. Listeners get `DEVICE_EVENT_STOP_FAILED` and can use the device again.
- Child devices from the devicetree, and all children of bus controllers such as I2C and UART, must be stopped before their parent. A listener can do that on `DEVICE_EVENT_STOPPING`.
- A caller that never releases its reference leaks the device, or keeps a static device from being destructed.
- Code that holds the lock of a device must not call functions on that device that take the lock, such as `device_get()`.
- A device from `device_for_each()` is only valid during the callback, unless the callback takes a reference.
- Counting the calls costs about 10 KB of flash on ESP32-S3.
- GPIO controllers, USB CDC devices and GPS don't have their calls counted. The controller of a USB CDC device calls it while it starts and stops, and the GPS driver locks its data itself.
