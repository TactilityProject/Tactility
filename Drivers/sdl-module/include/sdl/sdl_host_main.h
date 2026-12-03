// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*SdlHostMainFunction)(void);

/**
 * @brief Runs main_function in a FreeRTOS task on a separate thread and the SDL main loop on the calling thread.
 * Must be called from the real OS main thread, once. Never returns.
 */
void sdl_host_main(SdlHostMainFunction main_function);

#ifdef __cplusplus
}
#endif
