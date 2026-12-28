# 0046. Apps build their own windows

- Status: Proposed
- Date: 2026-12-25

## Context

Only the topmost window has live widgets, because widgets of windows that are not visible use memory that is scarce on small devices (ADR 0008). A window that resurfaces is built again.

The window manager does that by calling the `create_widgets` function of the app, on the task of the app that closes:

- The stack of an app must fit the widgets of whatever app is below it. The author of an app can't know that, and an overflow is blamed on the wrong app.
- `exit()` and `abort()` can't end the right app there, so they restart the device (ADR 0045).
- Widget pointers of the app dangle after its window was covered, unless it adds a `destroy_widgets` function.

Alternatives considered:

- Calling `create_widgets` on the LVGL task. Its stack must then fit the largest window of all apps, and the display stops while a window is built.
- Keeping the widgets of covered windows. That costs the memory that ADR 0008 saves.

## Decision

- Only the topmost window has live widgets, as before.
- The app builds the widgets on its own task. The window manager only signals the event group that the app gave to `window_manager_open()`.
- An event means that something changed, not what the state is. The app calls `window_manager_begin()`, which returns false when the window is covered, and says whether the window is new and must be filled. An event that is dropped or late does no harm.
- The app uses its widgets between `window_manager_begin()` and `window_manager_end()`, where they always exist. The LVGL lock is held in between.
- Window events have their own channel, `window_event_channel()`. They are not app events.
- The display keeps its old contents until the first `window_manager_end()`, for at most 200 ms, so the empty window isn't visible.
- `window_manager_create()`, `window_manager_create_ext()` and `window_manager_remove()` are deprecated. They keep working for existing apps until they are removed.

LVGL callbacks, such as clicks and custom drawing, and the result functions of dialogs stay callbacks.

## Consequences

- An app needs a stack for its own widgets only, once the apps below it are converted.
- `exit()` and `abort()` end only the app while it builds its widgets.
- An app that is busy on its main task when its window resurfaces shows an empty window after 200 ms. Such work belongs on another task.
- A window switch redraws the whole display, not only the area of the window.
- Code of an app that uses its widgets on another task, or in a timer, still has to handle that they can be deleted.
