// SPDX-License-Identifier: Apache-2.0
#pragma once

/** Tells app_resources_lock() that the calling thread isn't a FreeRTOS task. Call it before the thread uses app/resources.h. */
void app_posix_set_plain_thread();

bool app_posix_is_plain_thread();
