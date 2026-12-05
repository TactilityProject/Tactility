// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <gps_uart/private/ubx.h>

#include <gps/gps.h>

#include <cstddef>
#include <cstdint>

namespace gps_uart {

/** The UART connection to a receiver */
class SerialPort {
public:
    virtual bool write(const uint8_t* data, size_t size) = 0;
    /** Waits at most timeout_ms for a byte. @return false when none arrived */
    virtual bool read_byte(uint8_t& out, uint32_t timeout_ms) = 0;
    virtual uint32_t millis() = 0;
    /** @return true when the device stops, which ends all waiting */
    virtual bool is_cancelled() = 0;

protected:
    ~SerialPort() = default;
};

/** What the driver knows about the receiver. It outlives a start and stop of the device. */
struct ReceiverState {
    /** The detected model, or GPS_MODEL_UNKNOWN when nothing was detected yet or the receiver only streams NMEA */
    GpsModel model;
    /** The receiver needs no configuration (anymore) */
    bool configured;
};

enum class CheckResult { Configured, NotConfigured, NoResponse };

/** Waits for a sentence with a valid checksum. @return false on timeout or cancellation */
bool nmea_wait_for_sentence(SerialPort& port, uint32_t timeout_ms);

/** Identifies a u-blox receiver with UBX-MON-VER. @return GPS_MODEL_UNKNOWN when it doesn't answer */
GpsModel ublox_identify(SerialPort& port, UbxParser& parser, int attempts);

/** Reads back whether the receiver already has the configuration of ublox_configure() */
CheckResult ublox_check(SerialPort& port, UbxParser& parser, GpsModel model);

/** Configures the NMEA output and stores the configuration. @return true when the receiver accepted all of it */
bool ublox_configure(SerialPort& port, UbxParser& parser, GpsModel model);

enum class PrepareResult { Ready, Cancelled };

/**
 * Makes the receiver ready to stream NMEA: it checks, configures or detects the receiver when needed.
 * Without a configured model, the receiver can have been swapped, so a configured receiver is identified again.
 * @param[in] configured_model the model from the device configuration
 * @param[in,out] state the knowledge about the receiver, updated with the outcome
 */
PrepareResult receiver_prepare(SerialPort& port, UbxParser& parser, GpsModel configured_model, ReceiverState& state);

} // namespace gps_uart
