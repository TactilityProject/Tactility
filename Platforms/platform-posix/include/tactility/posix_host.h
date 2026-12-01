// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*PosixHostMainFunction)(void);

/**
 * @brief Starts FreeRTOS on a new thread, with main_function as its first task, and returns.
 * Call it once from the real OS main thread, which stays a plain thread for the platform's main loop (e.g. SDL).
 */
void posix_host_start(PosixHostMainFunction main_function);

#ifdef __cplusplus
}
#endif
