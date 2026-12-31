# Architecture: App Framework

Apps are event-driven, C API (`app-module`, `<app/*.h>`), not a C++ class (ADR 0005). Each app has an `AppManifest` and a `main(argc, argv)` entry point, like C program's `main()`. Every app instance gets its own dedicated task.

The arguments come from other apps and from the development server: when they are missing or invalid, log an error and return a non-zero result. Don't use `check()` on them.

Lifecycle and inter-app communication go through `app_manager_*()` (`app/manager.h`) and `app_event_*()` (`app/event.h`):

Apps are registered at startup via `app_manager_add()`. External apps have a `manifest.properties`, or are side-loaded as binaries (see `app/loader.h`'s `AppLoaderApi`).

Apps can be loaded from:

- memory (`APP_LOCATION_MEMORY`)
- a path pointing to an install folder where an `.app` file was installed (`APP_LOCATION_PATH`)
- a path pointing to an `.elf` or `.so` file (`APP_LOCATION_PATH`)

Apps can build optional UI via the LVGL window-manager module (see `lvgl.md`).

Apps that hold a radio, port or audio device, or that show one set of data (e.g. settings apps), set `APP_MANIFEST_FLAG_SINGLE_INSTANCE` (`app.N.singleInstance=true`). Apps whose windows have a subject of their own (a file, chat or shell session) don't. Code that opens an app for the user, e.g. a launcher or a notification, calls `window_manager_start_app()` (`<lvgl_window_manager/window_manager.h>`), which shows the running window of such an app.

The start menu groups apps by `menu_category` (`app.N.category` in `manifest.properties`), which is `APP_MENU_CATEGORY_OTHER` by default (ADR 0047).

## Signals

Ctrl+C in the shell follows the app's `ISIG` termios flag (ADR 0031). It is set by default: the shell sends `SIGINT` and drops the key. Apps that read Ctrl+C as a key clear `ISIG` with `tcsetattr()` on stdin.
Programs that forward keys to an app they run send `SIGINT` for Ctrl+C when `app_signal_is_isig_set()` (`<app/signal.h>`) is true. `raise()` signals only the calling app instance.

## Ending

The system removes what an app leaves behind (ADR 0045): tasks, timers, event subscriptions, services, windows, the overlay and LVGL timers. It finds them by the address of their callback, not by the task that made them.

- A new API that keeps a callback of an app must be covered by `<tactility/code_range.h>` or by a listener that is added with `app_scheduler_add_listener()` (`<app/scheduler.h>`). Listeners don't call functions of the app.
- Call functions of an app under a lock only between `app_scheduler_block_exit()` and `app_scheduler_allow_exit()`.
- Give notifications that apps send an action with `notification_context_set_app_action()`. `notification_context_set_action()` is for firmware code only.

## Safe mode

The boot menu (shown after a crash in the code of an app or kernel module, a boot loop, or input during the first second of the boot logo) can start safe mode (ADR 0026). Code that enables a radio, imports provisioning files or loads external code when the system starts must check `safe_mode_is_active()` (`<tactility/safe_mode.h>`) and skip that work.
