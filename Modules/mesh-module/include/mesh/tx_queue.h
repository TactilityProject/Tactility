// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <mesh/backend.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * A transmit queue for backends that have no scheduling of their own. It sends frames in order as soon as the radio is
 * free and the duty cycle allows. A frame that found the channel busy is tried again every
 * MESH_CHANNEL_BUSY_RETRY_DELAY_MS, until mesh_host_get_channel_busy_limit_ms() passed.
 * All functions are called from backend functions, on the service thread. mesh_tx_queue_create() and
 * mesh_tx_queue_destroy() can also be called from the backend's create and destroy functions.
 */
struct MeshTxQueue;

/**
 * Called when a frame with a @a seq other than 0 was transmitted or failed, also during mesh_tx_queue_add(). Not called for
 * a cancelled frame. The backend reports the message with mesh_host_message_transmitted(), or sends the frame again later.
 */
typedef void (*MeshTxQueueDoneCallback)(void* context, uint32_t seq, bool transmitted);

/**
 * @param[in] limit the number of frames that can wait
 * @param[in] on_done optional. Without it, the queue reports messages with mesh_host_message_transmitted().
 * @return NULL when out of memory
 */
struct MeshTxQueue* mesh_tx_queue_create(struct MeshHost* host, size_t limit, MeshTxQueueDoneCallback on_done, void* context);

void mesh_tx_queue_destroy(struct MeshTxQueue* queue);

/**
 * Queue a frame and start transmitting when possible.
 * @param[in] seq the message this frame belongs to, 0 for frames that don't belong to a message
 * @retval ERROR_OUT_OF_RANGE when the frame is empty or too long
 * @retval ERROR_RESOURCE when the queue is full
 */
error_t mesh_tx_queue_add(struct MeshTxQueue* queue, const uint8_t* data, size_t length, uint32_t seq);

/**
 * Like mesh_tx_queue_add(), for a frame that mesh_tx_queue_cancel_tag() can cancel
 * @param[in] tag identifies the frame for the backend, not 0
 */
error_t mesh_tx_queue_add_tagged(struct MeshTxQueue* queue, const uint8_t* data, size_t length, uint32_t seq, uint64_t tag);

/** Remove the waiting frames of message @a seq. A frame of it that is being transmitted isn't retried. */
void mesh_tx_queue_cancel(struct MeshTxQueue* queue, uint32_t seq);

/** Remove the waiting frames with @a tag. A frame with it that is being transmitted isn't retried. */
void mesh_tx_queue_cancel_tag(struct MeshTxQueue* queue, uint64_t tag);

/** Start transmitting the next frame when possible. Call it from on_tick(). */
void mesh_tx_queue_pump(struct MeshTxQueue* queue);

/** Call it from on_transmit_done() */
void mesh_tx_queue_on_transmit_done(struct MeshTxQueue* queue, enum MeshTransmitResult result);

/** See MeshBackendApi.get_tx_queue_info */
void mesh_tx_queue_get_info(struct MeshTxQueue* queue, uint32_t* length, bool* duty_cycle_blocked);

#ifdef __cplusplus
}
#endif
