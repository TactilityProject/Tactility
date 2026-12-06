// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <gps/gps.h>

#include <cstddef>
#include <cstdint>

namespace gps_uart {

/** Longer than the 82 characters of NMEA 0183, for receivers that exceed it */
constexpr size_t NMEA_MAX_LINE = 128;

/** Collects NMEA sentences from a byte stream that can also hold binary data */
class NmeaLineReader {
public:
    /** @return true when the byte completed a sentence, which line() then holds without line ending */
    bool feed(uint8_t byte);

    const char* line() const { return buffer; }

private:
    char buffer[NMEA_MAX_LINE + 1] {};
    size_t length = 0;
    bool collecting = false;
};

/** @return the NMEA 4.10 system ID of a GSA sentence, or 0 when it has none */
uint8_t nmea_gsa_system_id(const char* sentence);

/**
 * Parses an RMC, GGA, GSV or GSA sentence into an event, including talker and system_id.
 * @return false for other sentences and for sentences that are invalid
 */
bool nmea_parse_event(const char* sentence, GpsEvent& event);

} // namespace gps_uart
