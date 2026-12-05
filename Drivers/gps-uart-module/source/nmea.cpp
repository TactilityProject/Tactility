// SPDX-License-Identifier: Apache-2.0
#include <gps_uart/private/nmea.h>

#include <cstring>

namespace gps_uart {

// Field index of the system ID in a GSA sentence, counting the sentence type as field 0
constexpr int GSA_SYSTEM_ID_FIELD = 18;

bool NmeaLineReader::feed(uint8_t byte) {
    if (byte == '$') {
        collecting = true;
        length = 0;
    }
    if (!collecting) {
        return false;
    }
    if (byte == '\r' || byte == '\n') {
        collecting = false;
        buffer[length] = 0;
        return length > 1;
    }
    if (byte < 0x20 || byte > 0x7E || length == NMEA_MAX_LINE) {
        collecting = false;
        return false;
    }
    buffer[length++] = static_cast<char>(byte);
    return false;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

uint8_t nmea_gsa_system_id(const char* sentence) {
    int field = 0;
    const char* position = sentence;
    while (*position != 0 && *position != '*' && field < GSA_SYSTEM_ID_FIELD) {
        if (*position == ',') {
            field++;
        }
        position++;
    }
    if (field != GSA_SYSTEM_ID_FIELD) {
        return 0;
    }
    const int value = hex_value(position[0]);
    if (value < 0) {
        return 0;
    }
    const char next = position[1];
    if (next != 0 && next != '*' && next != ',') {
        return 0;
    }
    return static_cast<uint8_t>(value);
}

bool nmea_parse_event(const char* sentence, GpsEvent& event) {
    event = {};
    bool parsed;
    switch (minmea_sentence_id(sentence, false)) {
        case MINMEA_SENTENCE_RMC:
            event.type = GPS_EVENT_MESSAGE_RMC;
            parsed = minmea_parse_rmc(&event.data.rmc, sentence);
            break;
        case MINMEA_SENTENCE_GGA:
            event.type = GPS_EVENT_MESSAGE_GGA;
            parsed = minmea_parse_gga(&event.data.gga, sentence);
            break;
        case MINMEA_SENTENCE_GSV:
            event.type = GPS_EVENT_MESSAGE_GSV;
            parsed = minmea_parse_gsv(&event.data.gsv, sentence);
            break;
        case MINMEA_SENTENCE_GSA:
            event.type = GPS_EVENT_MESSAGE_GSA;
            parsed = minmea_parse_gsa(&event.data.gsa, sentence);
            event.system_id = nmea_gsa_system_id(sentence);
            break;
        default:
            return false;
    }
    if (!parsed) {
        return false;
    }
    if (!minmea_talker_id(event.talker, sentence)) {
        event.talker[0] = 0;
    }
    return true;
}

} // namespace gps_uart
