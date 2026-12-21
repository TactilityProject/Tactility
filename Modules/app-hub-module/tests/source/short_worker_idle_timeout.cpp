// Replaces the timeout of app-hub-module, which is 5 seconds, to keep the tests short.
#include <app_hub/app_hub_service.h>

uint32_t app_hub_get_worker_idle_timeout_ms() { return 500; }
