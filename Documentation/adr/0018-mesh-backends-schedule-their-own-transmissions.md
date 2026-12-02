# 0018. Mesh backends schedule their own transmissions

- Status: Accepted
- Date: 2026-12-02

## Context

The mesh service runs protocol backends (MeshCore, Meshtastic) on one radio. The official implementations of these protocols decide when a frame goes out: random retransmit delays, delays based on the signal quality of a received packet, contention windows and their own airtime budget. A queue in the service that sends frames in order can only approximate that, and an official implementation that runs as a backend would schedule twice.

The duty cycle of a region is a legal limit (e.g. 1% or 10% in Europe). A backend's own budget can be configured wrong, e.g. MeshCore's default allows 50% airtime.

## Decision

- Each backend owns its transmit queue and decides when a frame is sent. The service starts a transmission right away when asked (`mesh_host_transmit_now()`), and reports when it's done (`on_transmit_done`).
- The service keeps track of the airtime and refuses a transmission that would exceed the duty cycle of the region. Backends budget the airtime themselves and treat this limit as a safety net, not as their scheduler.
- A backend can ask to be called earlier than the regular tick (`mesh_host_schedule_tick()`), for timing that's finer than a second.
- Backends without scheduling of their own use the shared transmit queue of the mesh module (`<mesh/tx_queue.h>`).
- The service owns the radio, its configuration, received frames, messages, contacts and the app API.

## Consequences

- An official protocol implementation can run as a backend with its own timing.
- Each backend reports its queue (length, held back by the duty cycle) and handles cancelled messages.
- A backend with a scheduling bug can't break the legal duty cycle, but it can still send at the wrong moments.
