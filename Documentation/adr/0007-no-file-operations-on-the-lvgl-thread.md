# 0007. No file operations on the LVGL thread

- Status: Accepted
- Date: 2026-12-01

## Context

A file read can block the whole UI. `create_widgets` can also run on another app's thread, which may have a small stack or a stack in external RAM that cannot access flash.

## Decision

Code on the LVGL thread does not do file operations, including reading or writing settings. This covers `create_widgets`, LVGL event callbacks, timers and anything under the LVGL lock.

- The app's own task does the file work and keeps the results in the app context.
- `create_widgets` and update functions only show cached state.
- Callbacks signal the app's task, for example with an event group bit.
- Calls that block on a service, such as `mesh_*` calls, follow the same rule.

## Consequences

- The UI stays responsive.
- Apps need an own task loop and cached state, which is more code than reading in place.
