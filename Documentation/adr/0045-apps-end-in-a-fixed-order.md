# 0045. Apps end in a fixed order that removes what they leave behind

- Status: Proposed
- Date: 2026-12-25

## Context

An app can end without cleaning up: by `exit()`, `abort()`, a failed `assert()`, a signal or an early `return`. Its code is unloaded after that, while the system still has pointers into it: windows, timers, event subscriptions and tasks. The next event or timer then runs freed code and crashes the device.

What an app leaves behind belongs to several modules, and `app-module` can't depend on most of them, such as the window manager.

The task that registers something doesn't tell which app owns it. The `create_widgets` function of a window can run on the task of another app (ADR 0008), and so can the callbacks of timers and events.

Alternatives considered:

- Relying on apps to clean up. `exit()` and `abort()` give them no opportunity to do so.
- Wrapping every function that registers something, with a list per app. Every new function needs a wrapper, and the wrapper only knows the current task.
- Isolating apps in processes. The chips have no MMU for that (see ADR 0026).

## Decision

The address of a callback decides who owns it. The app loader reports the code range of a loaded binary (`get_code_range` of `AppLoaderApi`), and whatever has a callback in that range belongs to that app.

An app ends in this order, on its own task:

1. The instance is marked as ending, which wakes its blocked stream reads and writes. Its app event subscriptions are removed.
2. Listeners get `APP_INSTANCE_PHASE_ENDING`. They release locks that the app still holds.
3. The tasks of the app get a second to end, and are deleted after that. A task that holds a mutex gets another second to release it.
4. Timers and event subscriptions are disarmed: their callbacks don't run anymore, but their memory stays valid, as static destructors of the app can still free it.
5. Listeners get `APP_INSTANCE_PHASE_ENDED`. They remove what still refers to the app, such as its windows, without calling its functions.
6. File descriptors are closed and the code is unloaded.
7. Memory of what was disarmed is freed, and listeners get `APP_INSTANCE_PHASE_UNLOADED`.

Modules take part with `app_scheduler_add_listener()` (`<app/scheduler.h>`). The kernel part is `<tactility/code_range.h>`.

This applies to all apps with a binary. The `cleanup` property of a manifest only decides whether memory and files are freed too.

A module that calls functions of an app while it holds a lock does so between `app_scheduler_block_exit()` and `app_scheduler_allow_exit()`. `exit()` and `abort()` don't end the app there, because the task can belong to another app and the lock would stay held. They restart the device instead.

A notification of an app has an app id and an argument as its action instead of a function, so it also works after the app ended.

## Consequences

- An app that ends without cleaning up doesn't crash the device later. A warning in the log names what it left behind.
- An app that leaves a task running takes up to a second longer to close.
- New APIs that keep a callback of an app must be covered by the code range functions or by a listener.
- LVGL animations, `lv_async_call()` and widgets on the top layers of LVGL aren't covered, nor are subscriptions made with deprecated functions.
- A mutex stays locked when its task doesn't release it within that second. The locks of the C library on the simulator aren't FreeRTOS mutexes, so they aren't covered.
- A code range is one contiguous block. A loader that places code in several blocks needs a list of ranges.
- On the simulator, instances of an app share one image, so its callbacks are only disarmed when the last instance ends. After `exit()`, the code is unloaded when the next app starts.
