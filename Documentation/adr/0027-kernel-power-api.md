# 0027. Kernel power API with power controllers

- Status: Proposed
- Date: 2026-12-12

## Context

Changing the power state of the system went through four unrelated mechanisms:

- Restart: `system_restart()`, a function pointer that the platform set.
- Power off: the `power_off` function of `PowerSupplyApi`. The Shutdown app called it on every power supply.
- Deep sleep: `SLEEP_CONTROLLER_TYPE` devices, with the `KERNEL_EVENT_DEEP_SLEEP_PREPARE` event.
- Standby: Tactility code that stops LVGL and waits for input.

Apps had to know which mechanism belongs to which action. There was no light sleep or suspend that keeps the RAM. Drivers that must prepare for a power change (e.g. a display that blanks itself) only got an event for deep sleep. Power off was part of the power supply API, which is about batteries and charging, so a driver whose only job is power off had to implement a battery API.

## Decision

The kernel has one power API, `<tactility/power.h>`:

- `power_is_supported(action)`, `power_is_supported_with_wake_time(action)` and `power_request(action, wake_after_ms)`.
- The actions are `POWER_ACTION_RESTART`, `POWER_ACTION_POWER_OFF`, `POWER_ACTION_SUSPEND`, `POWER_ACTION_LIGHT_SLEEP` and `POWER_ACTION_DEEP_SLEEP`:
  - SUSPEND keeps the RAM and resumes where it left off.
  - LIGHT_SLEEP is a short pause of the CPU.
  - DEEP_SLEEP loses the RAM, so waking up boots the system.
- `wake_after_ms` ends a sleep after a time. 0 wakes only from the wake sources.
- `power_get_wake_cause()` tells what ended the last sleep: `POWER_WAKE_CAUSE_TIMER`, `_PIN`, `_OTHER`, or `_NONE` when the system didn't wake from a sleep. After a deep sleep it is the cause of the boot. Power controllers report it with the optional `get_wake_cause` function of their API, and a pin takes precedence over the timer when both woke the system.

Hardware that can perform actions provides a device of the new type `POWER_CONTROLLER_TYPE` (`<tactility/drivers/power_controller.h>`):

- The ESP32 platform adds one that restarts the chip.
- `espressif,esp32-sleep` handles suspend, light sleep and deep sleep. Every MCU `.dtsi` has a `sleep0` node for it, so every ESP32 board can sleep on a timer. Boards add wake pins with `&sleep0 { wakeup-gpios = <...>; };`.
- PMIC drivers add a power controller child device for power off, next to their power supply.
- linux-desktop restarts, powers off and suspends the host.

Controllers report what can end a sleep with the optional `get_wake_sources` function of their API: `POWER_WAKE_SOURCE_TIMER`, `_PIN` and `_OTHER`. Without it a controller has a timer and another source. `power_request()` only uses a controller with a timer for a sleep with a wake time, and one with another source for a sleep without one: the system must not sleep without a way to wake up, and a controller must not ignore the wake time. `power_is_supported()` means the action works without a wake time, `power_is_supported_with_wake_time()` that it works with one. E.g. the ESP32 sleep controller without wake pins only sleeps with a wake time, and the linux-desktop suspend only without.

`power_request()`:

1. Returns `ERROR_NOT_SUPPORTED` without emitting events when nothing can perform the action.
2. Emits `KERNEL_EVENT_POWER_PREPARE` with the action, synchronously. For DEEP_SLEEP it also emits the deprecated `KERNEL_EVENT_DEEP_SLEEP_PREPARE`. When a prepare event can't be delivered, it cancels the action, emits `KERNEL_EVENT_POWER_RESUMED` and returns the error, as drivers that didn't get to prepare must not lose power.
3. Tries the ready controllers that support the action, until one succeeds. When they all fail, it tries the deprecated mechanisms (see below).
4. Emits `KERNEL_EVENT_POWER_RESUMED` after a SUSPEND or LIGHT_SLEEP returns, and after the action failed, so drivers that prepared can restore their state. Its `PowerEvent` holds the wake cause, or `POWER_WAKE_CAUSE_NONE` when the action failed. SUSPEND and LIGHT_SLEEP block the caller until the system woke up.
5. Runs one action at a time and returns `ERROR_RESOURCE_BUSY` while another one is in progress.

Standby stays in Tactility, as it needs LVGL and the input devices.

The old APIs keep working and are marked deprecated with `__attribute__((deprecated))`, which C and C++ both support:

- `system_restart.h`, `sleep_controller_deep_sleep()`, `KERNEL_EVENT_DEEP_SLEEP_PREPARE`, and the power off functions of the power supply API.
- `power_request()` falls back to them when no power controller performed the action:
  - power supplies for POWER_OFF, until one succeeds
  - sleep controllers for DEEP_SLEEP, but not with a wake time, as they can't wake on a timer
  - the function of `system_restart_set_function()` for RESTART

## Consequences

- Apps and services use one API for every power action, and can check support per action.
- Drivers get the prepare event for every action and filter on the ones they care about. A driver that changes state on `KERNEL_EVENT_POWER_PREPARE` restores it on `KERNEL_EVENT_POWER_RESUMED`.
- A driver that moves power off to a power controller returns false from its power supply's `supports_power_off()`, so the fallback doesn't try the same hardware again when the controller fails.
- Out-of-tree drivers and apps keep building, with deprecation warnings. The deprecated APIs can be removed with the next breaking SDK change.
- Apps that sleep on a timer check `power_is_supported_with_wake_time()`. Without wake pins, a board offers no sleep in the power menu, as it requests a sleep without a wake time.
- `PowerControllerApi` got `get_wake_sources` and `get_wake_cause` after it shipped in 0.9.0-beta.1, within the same SDK version. A controller built against the 0.9.0-beta.1 headers must be rebuilt. No such controllers exist outside this repository.
- Follow-up: a timeout for standby.
