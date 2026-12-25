# 0043. MIDI device type for the ports of every transport

- Status: Proposed
- Date: 2026-12-24

## Context

MIDI works over three transports, each with its own device type and API, and none of them works in both directions:

- `USB_HOST_MIDI_TYPE` (a MIDI device connected to our USB host) emits incoming messages, but can't send.
- `USB_MIDI_DEVICE_TYPE` (we are a USB MIDI device) can send, but drops incoming data.
- `BLUETOOTH_MIDI_TYPE` (we are a BLE MIDI peripheral) can send. Its driver queues incoming packets, but no API reads them.

An app needs code for every transport, and a new transport, such as a DIN connector on a UART, needs changes in every app. The formats differ too: USB has packets of 4 bytes with a cable number, BLE adds timestamps, and a UART carries a plain byte stream with running status.

System Exclusive (SysEx) messages have no maximum length, while event channels have events of a limited size (ADR 0039).

Alternatives considered:

- Separate device types for inputs and outputs, like the ports of the Web MIDI API. Most connections work in both directions, so they would need two devices with the same lifetime, and apps would have to find the output that belongs to an input.
- Receive and send functions in each of the three APIs. Apps would still need code for every transport.
- A MIDI service on top of the transports. Drivers in modules couldn't add ports without depending on it, and the device model already covers discovery and lifetime (ADR 0040).
- Raw byte streams instead of messages. Every app would need a parser, and events would have to keep the state of running status.
- SysEx in the same event as short messages. Every queued note would take the space of a SysEx chunk.

## Decision

The kernel gets a `MIDI_TYPE` device type (`tactility/drivers/midi.h`). A device of this type is a MIDI port: one connection that receives, sends or both.

- `midi_get_info()` returns the capabilities (`MIDI_CAPABILITY_INPUT`, `MIDI_CAPABILITY_OUTPUT`) and the number of cables per direction. Cables are the virtual ports of USB MIDI. Other transports have one cable.
- `midi_send()` takes a cable and one or more complete MIDI messages as bytes, including SysEx. It returns `ERROR_NOT_SUPPORTED` for a port without output. The driver converts the bytes to the format of its transport.
- `midi_event_channel()` has the channel messages, system common messages and real-time messages of all ports, with the port as source. An event holds a timestamp, the cable, the status byte and up to two data bytes.
- `midi_sysex_event_channel()` has SysEx messages in chunks of a fixed maximum size, with flags for the first and the last chunk. A first chunk also tells that an earlier message without a last chunk was aborted. Subscribers put them together, and discard an incomplete message when `event_take_lost()` returns true.
- Drivers emit with `midi_event_emit()` and `midi_sysex_event_emit()`. Active Sensing, which only keeps connections alive, isn't emitted.

The kernel has a parser that turns a byte stream into these events. It handles running status, and real-time messages within a SysEx message. Drivers of byte stream transports use this parser, and the USB host driver uses it per cable to put SysEx messages together. The BLE driver removes the timestamps of the packets first.

A port exists while it is connected. Starting and stopping a transport isn't part of `MIDI_TYPE`: advertising over BLE, claiming the USB device slot and setting the USB product name stay in `bluetooth_midi.h` and `usb_midi_device.h`. These devices create a `MIDI_TYPE` child when a host connects and destroy it when the host disconnects. The USB host driver creates one for each MIDI Streaming interface.

BLE and USB device drivers learn about connections on the tasks of their stacks, which can't create devices. They use `MidiPort` (`tactility/drivers/midi_port.h`), which creates and destroys the child device on the kernel worker. The packet formats of USB and BLE MIDI are in the kernel too (`usb_midi_packet.h`, `ble_midi_packet.h`), so every driver shares them and they are tested on the simulator.

`MIDI_TYPE` replaces `USB_HOST_MIDI_TYPE`, `usb_midi_message_t` and `usb_midi_event_channel()`, which are removed. `bluetooth_midi_send()` and `usb_midi_device_send()` are deprecated. They don't wait when the transport is busy, as before.

The work is done in this order: the device type with its parser and tests, the USB host driver in both directions, then the BLE and USB device drivers.

## Consequences

- Apps support every transport with one API, and find ports that appear and disappear with `device_event_channel()`.
- A driver for a DIN connector, a software synthesizer or the MIDI ports of the computer in the simulator only has to create a `MIDI_TYPE` device.
- The USB host sends and the BLE and USB device transports receive, which none of them did before.
- Apps that let the user start BLE or USB device mode still need the API of that transport for it.
- The order between SysEx and other messages isn't kept, because they have their own channels.
- Callbacks run on the task of the transport, so they must not block or call `midi_send()`. An app that forwards messages between ports uses a queue subscription.
- Removing `USB_HOST_MIDI_TYPE` and its events breaks the ABI. Apps that use them have to be changed and rebuilt, and the migration guide needs an entry.
- The port of a BLE or USB device driver appears shortly after the connection. Messages that arrive before that are dropped.
- When a connection returns before the kernel worker handled the disconnect, the port stays and apps don't notice.
- Boards that can't detect the USB voltage don't notice an unplugged cable, so the port of the USB device driver stays until USB MIDI is stopped or a host connects again.
