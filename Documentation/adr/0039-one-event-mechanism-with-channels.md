# 0039. One event mechanism with channels

- Status: Proposed
- Date: 2026-12-22

## Context

The kernel had five ways to deliver events: system event callbacks, system event poll subscriptions, device listeners, driver listeners and a subscription type per driver type (keyboard, gamepad, Wi-Fi, Bluetooth, radio and more). Each had its own locking, its own rules for removing a subscription during delivery, and its own bugs:

- `system_event_callback_remove()` didn't wait for a callback that was running, so the caller could free the context while the callback still used it.
- Subscriptions were matched by their callback, without the context, so two subscriptions with the same callback couldn't be told apart.
- Poll subscriptions kept only the last event, without telling the reader that events were lost.

Alternatives considered:

- Fix each mechanism on its own. The same fixes would be needed five times, and drivers would keep learning a new API per device type.
- A message queue per subscriber only, without callbacks. Many subscribers (drivers that prepare for sleep, the boot listeners) need to run on the emitting task before it continues.
- Zbus-style channels (Zephyr), with callback and queue subscribers on the same channel. This is what was chosen.

## Decision

Events go through channels of `<tactility/event.h>`. A channel (`struct EventChannel`) is defined statically with a name and the size of its largest event. The kernel creates its state on first use.

A subscription is an opaque handle (`struct EventSubscription*`) that the kernel allocates:

- `event_subscribe_callback()` calls a callback on the emitting task, without kernel locks held, so a callback can subscribe, unsubscribe (also itself) and emit.
- `event_subscribe_queue()` copies each event into a queue of a given depth and signals a bit of a `TaskEventGroup`. A full queue drops the oldest event and sets a flag that `event_take_lost()` returns.
- Both filter on a source (e.g. a device), or take all events with `NULL`.

`event_unsubscribe()` waits until no other task runs the callback of the subscription. Called from that callback, it doesn't wait for the call it is in.

The older mechanisms stay as deprecated wrappers on channels. System events have a channel per type: `system_event_channel()`. The lifecycle events of all devices share `device_event_channel()`, and those of all drivers `driver_event_channel()`.

Each driver type has a channel per kind of event, with the device as source, e.g. `keyboard_event_channel()` and `wifi_event_channel()`. Events that come often have their own channel, so they can't push others out of a queue: `gamepad_axes_event_channel()` and `bluetooth_peer_found_event_channel()`. Drivers emit with the function of their type, e.g. `wifi_event_emit()`, and keep no subscriber lists.

## Consequences

- A context can be freed as soon as `event_unsubscribe()` returns.
- Every event source is used in the same way, and a task can wait on events of several channels with one `TaskEventGroup`.
- A subscriber can take the events of one source only, e.g. one device, without filtering them itself.
- Subscribing allocates memory, so it can fail with `ERROR_OUT_OF_MEMORY`. The callers check the result.
- A callback must not wait for a task that unsubscribes it, or both wait forever. A task must not unsubscribe a callback while it holds a lock that the callback takes.
- While the deprecated functions exist, there are two APIs for the same events.
- A subscription to the events of a device can be made before the device starts, and stays valid when it stops.
- The order of events is only kept within a channel. A subscriber of Bluetooth events reads the found peers when the scan finished.
- Callbacks for the events of a device run on the task of its driver, so they must not block or call the device.
