// SPDX-License-Identifier: Apache-2.0
// Tests link their own app_hub_get_worker_idle_timeout_ms(), so this file must not define anything else.
#include <app_hub/app_hub_service.h>

uint32_t app_hub_get_worker_idle_timeout_ms() { return 5000; }
