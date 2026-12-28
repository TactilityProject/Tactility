// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;
struct Driver;

/**
 * For drivers whose transport reports connections on a task that can't create devices: a MIDI_TYPE child device
 * that exists while the transport is connected. The kernel worker creates and destroys it.
 */
struct MidiPort;

/**
 * @param[in] parent the parent of the child device
 * @param[in] name the name of the child device, which is copied
 * @param[in] driver the driver of the child device, with MIDI_TYPE as its type
 * @param[out] out_port the port, which starts disconnected. Release it with midi_port_free().
 * @retval ERROR_OUT_OF_MEMORY the allocation failed
 */
error_t midi_port_create(struct Device* parent, const char* name, struct Driver* driver, struct MidiPort** out_port);

/**
 * Sets the state of the connection. It doesn't wait for the device.
 * The device can stay when the connection returns before the kernel worker handled the disconnect.
 */
void midi_port_set_connected(struct MidiPort* port, bool connected);

/**
 * Sets the state to disconnected and destroys the device before it returns.
 * Make calls to the driver's send function return first. Don't call it from a listener of the device's events.
 * @retval ERROR_NONE the device doesn't exist anymore
 * @return otherwise the error of device_stop_remove(). Call it again later.
 */
error_t midi_port_disconnect(struct MidiPort* port);

/**
 * Does midi_port_disconnect() and frees the port. The transport must not use the port anymore.
 * When it fails, the port still exists. Call it again later.
 */
error_t midi_port_free(struct MidiPort* port);

/** @return the device with a reference that the caller releases with device_put(), or NULL while it doesn't exist */
struct Device* midi_port_get_device(struct MidiPort* port);

#ifdef __cplusplus
}
#endif
