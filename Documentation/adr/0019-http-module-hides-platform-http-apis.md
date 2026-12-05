# 0019. The http module hides platform HTTP APIs

- Status: Accepted
- Date: 2026-12-05

## Context

The http module had a backend per platform: `esp_http_client` on ESP32, and BSD sockets with mbedtls on the simulator. Both did the same work (TLS setup, certificates, chunked bodies, cancelling), so every fix and option had to be made twice, and the two behaved differently (e.g. the TLS version).

The module also exported about 40 `esp_http_client_*` functions and `esp_crt_bundle_attach()` to apps. Apps that used them were tied to ESP-IDF, and the exports kept `esp_http_client`, `http_parser`, `esp-tls` and `tcp_transport` in every firmware (about 38 KB of flash), even when nothing used them.

## Decision

- Apps and services use the C API of the http module (`<http/client.h>`, `<http/download.h>`, `<http/server.h>`). The module doesn't export platform HTTP or TLS APIs.
- Connection options (timeout, root certificate, TLS version) are set with `struct HttpClientConfig` (`http_client_config_init()`, `http_client_alloc_with_config()`, `http_download_start_with_config()`). A new option is a field in this config.
- ESP32 and POSIX share the backend that uses BSD sockets and mbedtls, as lwIP provides the sockets on ESP32. A platform may still get a backend of its own (`HttpClientBackend`) when it needs one.

## Consequences

- Options and fixes are made once, and behave the same on ESP32 and the simulator.
- The firmware no longer contains `esp_http_client`, `esp_http_server`, `esp-tls` and `tcp_transport`.
- External apps that called `esp_http_client_*` or `esp_crt_bundle_attach()` must move to the http module's API.
- Features that `esp_http_client` had and the module lacks (e.g. authentication, following redirects) are added to the module's API when they are needed.
