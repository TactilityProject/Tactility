# 0026. Safe mode after crashes in external code

- Status: Proposed
- Date: 2026-12-12

## Context

External apps and kernel modules are ELF binaries that run in the same address space as the firmware. ESP32 chips have no MMU that separates them, so a fault in their code reboots the whole device. When that code runs at every boot (an auto-start app, a kernel module of an app, a radio that is enabled on boot and triggers the bug), the device crashes again right after the reboot, and the user can't reach the UI to remove the cause.

Isolating apps (a syscall layer with PMP on RISC-V, or a WebAssembly runtime) would prevent the crash itself, but changes how apps call LVGL and the kernel. This decision limits the damage without that change.

## Decision

The panic handler records the culprit of a crash: the package id (or file name) of the loaded app or kernel module binary whose code is in the callstack. The ESP32 app loader keeps a table of the code regions of loaded binaries in internal RAM for this (`app_esp32/code_regions.h`), which the panic handler reads without a lock. The handler also counts crashes in a row that each happen within a minute of boot.

The Boot app shows a boot menu with the options "Normal" (selected) and "Safe mode" before the services start:

- after the crash screen, when the crash has a culprit or the count reaches two (a boot loop),
- when a key is pressed or the touch screen is touched during the first second of the boot logo, so the user can enter safe mode at any time. That second counts towards the minimum splash duration.

The crash screen itself only shows the QR code and a prompt, so it still fits small displays. Safe mode lasts one boot. The Boot app sets it with `safe_mode_set_active()` (`<tactility/safe_mode.h>`). In safe mode:

- Radios (Wi-Fi, Bluetooth, mesh) aren't enabled automatically. The user can still enable them.
- Wi-Fi provisioning files aren't imported.
- The kernel modules of apps aren't loaded, also not when an app is installed.
- Boot does as little as possible: the default launcher, no auto-start app and no boot scripts. Boot scripts and the custom boot logo are also skipped after any crash.
- A sticky notification tells the user that safe mode is active, until the restart.

Code that enables a radio or loads external code when the system starts checks `safe_mode_is_active()` and skips that work.

`abort()`, `assert()` and `check()` called by an app on its own main task end only the app, like `exit()` does, instead of the system. In a function that the window manager calls, such as `create_widgets`, they restart the device (ADR 0045).

## Consequences

- A crashing app or kernel module can be uninstalled from the UI after one reboot, instead of needing a reflash or an SD card edit.
- The user decides: a crash in an app that doesn't run at boot needs no safe mode, so the menu defaults to a normal boot.
- Devices without a keyboard or touch screen can't open the menu, and don't enter safe mode.
- Attribution is a heuristic: a firmware bug that crashes while an app's frame is on the stack also leads to the boot menu, and a crash with a corrupted callstack only has a culprit when it happens on the task of an app (ESP32 and ESP32-S3).
- Only binaries that the table holds (16 at a time) are attributed. The simulator has no safe mode, as its apps are shared libraries of the host process.
- An app that ends on `abort()` while it holds a lock of the system leaves that lock held, as an `exit()` does. The LVGL lock is released (ADR 0045).
- New features that start radios or external code automatically must honour safe mode.
