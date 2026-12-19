// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @return true when the network of the system that hosts the firmware is connected */
typedef bool (*NetworkHostCheck)(void);

/**
 * @return true when a network interface is connected, so connections to the internet can succeed.
 * This is the case when a WiFi station is connected, or when the host check of the platform reports a connection.
 */
bool network_is_available(void);

/**
 * Sets the check for the network of the host, for platforms that run on top of another operating system.
 * @param[in] host the check, or NULL to remove it
 */
void network_set_host_check(NetworkHostCheck host);

#ifdef __cplusplus
}
#endif
