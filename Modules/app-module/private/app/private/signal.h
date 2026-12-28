// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @return true when @a sig was pending for the app, after which it isn't anymore */
bool app_signal_take_pending(AppInstanceId app_instance_id, int sig);

/** @return true when the main task of the calling app instance returned or exited, so the calling task is about to be deleted */
bool app_is_ending(void);

#ifdef __cplusplus
}
#endif
