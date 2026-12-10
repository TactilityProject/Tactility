# 0023. Apps require the SDK modules they use

- Status: Accepted
- Date: 2026-12-10

## Context

The `TactilitySDK` component gave every app the headers of a fixed set of modules (on ESP32: app, crypt, gps, lvgl, lvgl-window-manager and service, on POSIX: nine modules), whether the app used them or not. An app's build files didn't show which parts of the firmware it depends on, and every module added to that set reached all apps.

The modules are prebuilt, so the set doesn't affect build time.

## Decision

`TactilitySDK` provides only the kernel, FreeRTOS and `app-module`. Apps list every other module they use in the `REQUIRES` of `tactility_component_register()`, on both platforms. LVGL is a module like any other: its headers come with `lvgl-module`.

When the public headers of a module include the headers of another module, the SDK module requires that module, so apps get it too. These dependencies are listed in `MODULE_SDK_REQUIRES` in `Buildscripts/release-sdk-shared.py`.

On POSIX, each SDK module is a header-only `INTERFACE` library, and `tactility_component_register()` links the ones in `REQUIRES`. Names that aren't SDK modules, such as ESP-IDF components, are ignored there.

## Consequences

- An app's `main/CMakeLists.txt` documents which modules it depends on.
- Existing apps that use other modules than `app-module` fail to compile until they add `REQUIRES`. The compiler reports the missing header.
- A module whose public headers start to include those of another module needs an entry in `MODULE_SDK_REQUIRES`.
