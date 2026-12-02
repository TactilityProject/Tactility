// SPDX-License-Identifier: Apache-2.0
#include <mesh/tx_queue.h>

#include <tactility/Memory.hpp>
#include <tactility/drivers/radio.h>
#include <tactility/log.h>
#include <tactility/std/deque.hpp>
#include <tactility/std/vector.hpp>

#include <algorithm>

constexpr auto* TAG = "mesh_tx_queue";

namespace {

constexpr int CHANNEL_BUSY_RETRIES = 3;

struct Frame {
    tt::std::vector<uint8_t> data;
    uint32_t seq = 0;
    int busyRetries = 0;
    bool cancelled = false;
};

} // namespace

struct MeshTxQueue {
    MeshHost* host = nullptr;
    size_t limit = 0;
    MeshTxQueueDoneCallback onDone = nullptr;
    void* context = nullptr;
    tt::std::deque<Frame> frames;
    /** The frame that is being transmitted */
    Frame current;
    bool transmitting = false;
    bool dutyCycleLogged = false;
};

namespace {

void finish(MeshTxQueue* queue, const Frame& frame, bool transmitted) {
    if (frame.seq == 0) {
        return;
    }
    mesh_host_message_transmitted(queue->host, frame.seq, transmitted);
    if (queue->onDone != nullptr) {
        queue->onDone(queue->context, frame.seq, transmitted);
    }
}

} // namespace

extern "C" {

MeshTxQueue* mesh_tx_queue_create(MeshHost* host, size_t limit, MeshTxQueueDoneCallback on_done, void* context) {
    auto* queue = tt::newObject<MeshTxQueue>();
    if (queue == nullptr) {
        return nullptr;
    }
    queue->host = host;
    queue->limit = limit;
    queue->onDone = on_done;
    queue->context = context;
    return queue;
}

void mesh_tx_queue_destroy(MeshTxQueue* queue) {
    tt::deleteObject(queue);
}

error_t mesh_tx_queue_add(MeshTxQueue* queue, const uint8_t* data, size_t length, uint32_t seq) {
    if (length == 0 || length > RADIO_RX_MAX_PACKET_LENGTH) {
        return ERROR_OUT_OF_RANGE;
    }
    if (queue->frames.size() >= queue->limit) {
        return ERROR_RESOURCE;
    }
    queue->frames.push_back(Frame { .data = tt::std::vector<uint8_t>(data, data + length), .seq = seq, .busyRetries = 0, .cancelled = false });
    mesh_tx_queue_pump(queue);
    return ERROR_NONE;
}

void mesh_tx_queue_cancel(MeshTxQueue* queue, uint32_t seq) {
    std::erase_if(queue->frames, [seq](const Frame& frame) { return frame.seq == seq; });
    if (queue->transmitting && queue->current.seq == seq) {
        queue->current.cancelled = true;
    }
}

void mesh_tx_queue_pump(MeshTxQueue* queue) {
    while (!queue->transmitting && !queue->frames.empty() && !mesh_host_is_transmitting(queue->host)) {
        const auto& next = queue->frames.front();
        if (!mesh_host_fits_duty_cycle(queue->host, next.data.size())) {
            if (!queue->dutyCycleLogged) {
                LOG_W(TAG, "Duty cycle budget used up, holding %u frames", (unsigned)queue->frames.size());
                queue->dutyCycleLogged = true;
            }
            return;
        }
        queue->dutyCycleLogged = false;

        queue->current = std::move(queue->frames.front());
        queue->frames.pop_front();
        const error_t result = mesh_host_transmit_now(queue->host, queue->current.data.data(), queue->current.data.size());
        if (result == ERROR_NONE) {
            queue->transmitting = true;
        } else if (result == ERROR_INVALID_STATE || result == ERROR_NOT_ALLOWED) {
            // Tried again at the next pump
            queue->frames.push_front(std::move(queue->current));
            return;
        } else {
            finish(queue, queue->current, false);
        }
    }
}

void mesh_tx_queue_on_transmit_done(MeshTxQueue* queue, MeshTransmitResult result) {
    if (!queue->transmitting) {
        return;
    }
    queue->transmitting = false;
    switch (result) {
        case MESH_TRANSMIT_DONE:
            finish(queue, queue->current, true);
            break;
        case MESH_TRANSMIT_CHANNEL_BUSY:
            if (queue->current.cancelled) {
                finish(queue, queue->current, false);
                break;
            }
            if (queue->current.busyRetries < CHANNEL_BUSY_RETRIES) {
                queue->current.busyRetries++;
                queue->frames.push_front(std::move(queue->current));
                break;
            }
            mesh_host_frame_dropped(queue->host);
            finish(queue, queue->current, false);
            break;
        case MESH_TRANSMIT_FAILED:
            finish(queue, queue->current, false);
            break;
    }
    mesh_tx_queue_pump(queue);
}

void mesh_tx_queue_get_info(MeshTxQueue* queue, uint32_t* length, bool* duty_cycle_blocked) {
    *length = static_cast<uint32_t>(queue->frames.size());
    *duty_cycle_blocked = !queue->transmitting && !queue->frames.empty() && !mesh_host_fits_duty_cycle(queue->host, queue->frames.front().data.size());
}

} // extern "C"
