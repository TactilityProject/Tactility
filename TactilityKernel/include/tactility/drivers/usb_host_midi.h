// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/error.h>
#include <tactility/event.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;
struct DeviceType;

/**
 * Decoded USB MIDI message.
 *
 * `status` encodes both message type and channel:
 *   type    = status & 0xF0  (0x80=NoteOff, 0x90=NoteOn, 0xB0=CC, 0xC0=PC, 0xE0=PitchBend, ...)
 *   channel = status & 0x0F  (0–15)
 */
typedef struct {
    uint8_t cable;  /**< USB cable number (0–15, almost always 0) */
    uint8_t status; /**< MIDI status byte */
    uint8_t data1;  /**< First data byte */
    uint8_t data2;  /**< Second data byte */
} usb_midi_message_t;

/**
 * A USB_HOST_MIDI_TYPE device exists while a USB MIDI interface is connected.
 */
extern const struct DeviceType USB_HOST_MIDI_TYPE;

struct UsbMidiEvent {
    /** Microseconds since boot, set when the event is emitted */
    uint64_t timestamp;
    usb_midi_message_t message;
};

/** A queue depth for usb_midi_event_channel() that holds bursts such as chords and controller sweeps */
#define USB_MIDI_EVENT_QUEUE_CAPACITY 32

/**
 * The channel of the incoming messages of all USB MIDI devices, with the MIDI device as source and a UsbMidiEvent as data.
 * Callbacks run on the task of the USB transport, so they must not block.
 * Unsubscribe from a device on its DEVICE_EVENT_STOPPING: the next connection can reuse the same device pointer.
 */
struct EventChannel* usb_midi_event_channel(void);

/**
 * For drivers: emits a message.
 * @param[in] device the MIDI device
 * @param[in] message the message
 */
error_t usb_midi_event_emit(struct Device* device, const usb_midi_message_t* message);

/** @deprecated Use event_subscribe_queue() with usb_midi_event_channel(). Fields other than `bit` are for internal use only. */
struct UsbMidiEventSubscription {
    /** The bit of the event group that an event signals */
    uint32_t bit;

    struct {
        struct EventSubscription* subscription;
    } internal;
};

/** @deprecated Use event_subscribe_queue() with usb_midi_event_channel() */
__attribute__((deprecated("Use event_subscribe_queue() with usb_midi_event_channel()")))
error_t usb_midi_event_subscribe(struct UsbMidiEventSubscription* sub, struct TaskEventGroup* event_group, struct Device* device);

/** @deprecated Use event_unsubscribe() */
__attribute__((deprecated("Use event_unsubscribe()")))
error_t usb_midi_event_unsubscribe(struct UsbMidiEventSubscription* sub);

/** @deprecated Use event_poll() */
__attribute__((deprecated("Use event_poll()")))
error_t usb_midi_event_poll(struct UsbMidiEventSubscription* sub, struct UsbMidiEvent* out_event);

#ifdef __cplusplus
}
#endif
