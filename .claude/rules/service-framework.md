# Architecture: Service Framework

Services are a C API (`service-module`, `<service/*.h>`), not a C++ class (ADR 0005). Each service has a `ServiceManifest` (`id`, `create_service`/`destroy_service` for its custom data, `on_start`/`on_stop` callbacks) registered via `service_manager_add()`, and is started/stopped via `service_manager_start()`/`service_manager_stop()`. Services are long-running background processes (GUI, Wi-Fi, loader, statusbar, GPS, etc.).

Mesh backends decide when frames are sent: the mesh service starts a transmission when asked and refuses frames that exceed the duty cycle of the region. Backends without scheduling of their own use `<mesh/tx_queue.h>` (ADR 0018).
