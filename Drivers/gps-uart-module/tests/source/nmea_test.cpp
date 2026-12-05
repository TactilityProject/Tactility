// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <gps_uart/private/nmea.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace gps_uart;

/** @return the sentence with '$' and checksum */
static std::string sentence(const char* body) {
    uint8_t checksum = 0;
    for (const char* c = body; *c != 0; c++) {
        checksum ^= static_cast<uint8_t>(*c);
    }
    char suffix[4];
    snprintf(suffix, sizeof(suffix), "*%02X", checksum);
    return std::string("$") + body + suffix;
}

TEST_CASE("nmea_parse_event parses RMC with its talker") {
    const auto line = sentence("GNRMC,123519.00,A,4807.038,N,01131.000,E,0.022,,230394,,,A,V");
    GpsEvent event;
    REQUIRE(nmea_parse_event(line.c_str(), event));
    CHECK_EQ(event.type, GPS_EVENT_MESSAGE_RMC);
    CHECK_EQ(std::string(event.talker), "GN");
    CHECK_EQ(event.system_id, 0);
    CHECK(event.data.rmc.valid);
    CHECK_EQ(event.data.rmc.time.hours, 12);
}

TEST_CASE("nmea_parse_event parses GGA and GSV") {
    GpsEvent event;
    const auto gga = sentence("GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");
    REQUIRE(nmea_parse_event(gga.c_str(), event));
    CHECK_EQ(event.type, GPS_EVENT_MESSAGE_GGA);
    CHECK_EQ(std::string(event.talker), "GP");
    CHECK_EQ(event.data.gga.satellites_tracked, 8);

    const auto gsv = sentence("GLGSV,1,1,02,65,45,120,38,66,30,200,32,1");
    REQUIRE(nmea_parse_event(gsv.c_str(), event));
    CHECK_EQ(event.type, GPS_EVENT_MESSAGE_GSV);
    CHECK_EQ(std::string(event.talker), "GL");
    CHECK_EQ(event.data.gsv.total_sats, 2);
}

TEST_CASE("nmea_parse_event reads the system ID of GSA") {
    GpsEvent event;
    const auto galileo = sentence("GNGSA,A,3,02,03,05,,,,,,,,,,1.9,1.0,1.6,3");
    REQUIRE(nmea_parse_event(galileo.c_str(), event));
    CHECK_EQ(event.type, GPS_EVENT_MESSAGE_GSA);
    CHECK_EQ(std::string(event.talker), "GN");
    CHECK_EQ(event.system_id, 3);
    CHECK_EQ(event.data.gsa.fix_type, 3);
    CHECK_EQ(event.data.gsa.sats[0], 2);

    const auto legacy = sentence("GPGSA,A,3,04,05,,09,12,,,24,,,,,2.5,1.3,2.1");
    REQUIRE(nmea_parse_event(legacy.c_str(), event));
    CHECK_EQ(event.system_id, 0);
    CHECK_EQ(std::string(event.talker), "GP");
}

TEST_CASE("nmea_gsa_system_id handles hexadecimal and missing values") {
    CHECK_EQ(nmea_gsa_system_id("$GNGSA,A,3,,,,,,,,,,,,,1.0,1.0,1.0,4*00"), 4);
    CHECK_EQ(nmea_gsa_system_id("$GNGSA,A,3,,,,,,,,,,,,,1.0,1.0,1.0,F"), 15);
    CHECK_EQ(nmea_gsa_system_id("$GNGSA,A,3,,,,,,,,,,,,,1.0,1.0,1.0,*00"), 0);
    CHECK_EQ(nmea_gsa_system_id("$GNGSA,A,3,,,,,,,,,,,,,1.0,1.0,1.0*00"), 0);
    CHECK_EQ(nmea_gsa_system_id("$GNGSA,A,3,,,,,,,,,,,,,1.0,1.0,1.0,12*00"), 0);
}

TEST_CASE("nmea_parse_event ignores other and invalid sentences") {
    GpsEvent event;
    CHECK_FALSE(nmea_parse_event(sentence("GPGLL,4916.45,N,12311.12,W,225444,A,").c_str(), event));
    CHECK_FALSE(nmea_parse_event(sentence("GPTXT,01,01,02,ANTSTATUS=OK").c_str(), event));
    CHECK_FALSE(nmea_parse_event("$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*00", event));
}

TEST_CASE("NmeaLineReader collects sentences and skips binary data") {
    NmeaLineReader reader;
    const uint8_t stream[] = { 0xB5, 0x62, 0x05, 0x01, '$', 'G', 'P', 'X', '\r', '\n', 'x', '$', 'A', 0x01, 'B', '\n', '$', 'C', 'D', '\n' };
    std::vector<std::string> lines;
    for (auto byte : stream) {
        if (reader.feed(byte)) {
            lines.emplace_back(reader.line());
        }
    }
    REQUIRE_EQ(lines.size(), 2);
    CHECK_EQ(lines[0], "$GPX");
    CHECK_EQ(lines[1], "$CD");
}

TEST_CASE("NmeaLineReader drops lines that are too long") {
    NmeaLineReader reader;
    reader.feed('$');
    for (size_t i = 0; i < NMEA_MAX_LINE + 10; i++) {
        CHECK_FALSE(reader.feed('A'));
    }
    CHECK_FALSE(reader.feed('\n'));
}
