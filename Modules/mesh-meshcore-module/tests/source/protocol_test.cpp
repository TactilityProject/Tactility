#include "doctest.h"

#include <mesh_meshcore/meshcore_backend.h>
#include <mesh_meshcore/meshcore_lpp.h>
#include <mesh_meshcore/meshcore_protocol.h>

#include <Utils.h>

#include <cstdlib>
#include <cstring>
#include <string>

TEST_CASE("MeshCore public channel hash matches the well-known value") {
    uint8_t hash;
    mesh::Utils::sha256(&hash, 1, MESHCORE_PUBLIC_CHANNEL_KEY, 16);
    // The public channel is addressed with hash 0x11
    CHECK_EQ(hash, 0x11);
}

TEST_CASE("MeshCore hashtag channel keys are derived from the name") {
    uint8_t key[16];
    uint8_t again[16];
    meshcore_hashtag_channel_key("#test", key);
    meshcore_hashtag_channel_key("#test", again);
    CHECK(memcmp(key, again, sizeof(key)) == 0);
    meshcore_hashtag_channel_key("#other", again);
    CHECK(memcmp(key, again, sizeof(key)) != 0);
}

TEST_CASE("MeshCore contact URIs match the format of the MeshCore app") {
    uint8_t key[MESHCORE_PUBLIC_KEY_SIZE];
    const char* hex = "9cd8fcf22a47333b591d96a2b848b73f457b1bb1a3ea2453a885f9e5787765b1";
    for (size_t i = 0; i < sizeof(key); i++) {
        char pair[3] = { hex[i * 2], hex[i * 2 + 1], '\0' };
        key[i] = (uint8_t)strtoul(pair, nullptr, 16);
    }

    char uri[256];
    REQUIRE(meshcore_build_contact_uri("Example Contact", key, 1, uri, sizeof(uri)));
    CHECK_EQ(std::string(uri), "meshcore://contact/add?name=Example+Contact&public_key=9cd8fcf22a47333b591d96a2b848b73f457b1bb1a3ea2453a885f9e5787765b1&type=1");

    REQUIRE(meshcore_build_contact_uri("Ken's deck&co", key, 2, uri, sizeof(uri)));
    CHECK_EQ(std::string(uri).substr(0, 52), "meshcore://contact/add?name=Ken%27s+deck%26co&public");

    // Too small for the URI
    CHECK_FALSE(meshcore_build_contact_uri("Example Contact", key, 1, uri, 60));
}

TEST_CASE("a MeshCore preset needs the region that allows its frequency") {
    const auto presetIndex = [](const char* name) {
        for (size_t i = 0; meshcore_backend_api.presets[i] != nullptr; i++) {
            if (strcmp(meshcore_backend_api.presets[i], name) == 0) {
                return i;
            }
        }
        FAIL("unknown preset");
        return size_t(0);
    };
    RadioRegion region = RADIO_REGION_UNSET;

    CHECK_EQ(meshcore_backend_api.get_preset_region(presetIndex("Netherlands"), RADIO_REGION_US_915, &region), ERROR_NONE);
    CHECK_EQ(region, RADIO_REGION_EU_868);
    CHECK_EQ(meshcore_backend_api.get_preset_region(presetIndex("Australia"), RADIO_REGION_EU_868, &region), ERROR_NONE);
    CHECK_EQ(region, RADIO_REGION_AU_915);
    CHECK_EQ(meshcore_backend_api.get_preset_region(presetIndex("USA"), RADIO_REGION_US_915, &region), ERROR_NONE);
    CHECK_EQ(region, RADIO_REGION_US_915);
    CHECK_EQ(meshcore_backend_api.get_preset_region(presetIndex("EU 433MHz (Narrow)"), RADIO_REGION_EU_868, &region), ERROR_NONE);
    CHECK_EQ(region, RADIO_REGION_EU_433);
    CHECK_EQ(meshcore_backend_api.get_preset_region(presetIndex("Default"), RADIO_REGION_JP_920, &region), ERROR_NONE);
    CHECK_EQ(region, RADIO_REGION_JP_920);
}

TEST_CASE("a region scope limits a packet with a code that other MeshCore nodes compute the same way") {
    // The key and codes were computed with an independent HMAC-SHA256
    uint8_t key[16];
    meshcore_scope_key("nl", key);
    const uint8_t expected[16] = { 0xa8, 0x28, 0x9f, 0x73, 0x66, 0x5c, 0x28, 0x05, 0x7d, 0x4f, 0x38, 0x15, 0xa6, 0x00, 0x29, 0x21 };
    CHECK_EQ(memcmp(key, expected, sizeof(key)), 0);
    uint8_t hashtagKey[16];
    meshcore_scope_key("#nl", hashtagKey);
    CHECK_EQ(memcmp(key, hashtagKey, sizeof(key)), 0);

    // Payload type 2 is a text message, 4 an advert
    uint16_t code = 0;
    REQUIRE(meshcore_transport_code(key, 2, reinterpret_cast<const uint8_t*>("hello"), 5, &code));
    CHECK_EQ(code, 0xEEC8);
    REQUIRE(meshcore_transport_code(key, 4, nullptr, 0, &code));
    CHECK_EQ(code, 0xF329);
}

TEST_CASE("a MeshCore preset only gives a radio profile in a region that allows its frequency") {
    size_t netherlands = 0;
    while (strcmp(meshcore_backend_api.presets[netherlands], "Netherlands") != 0) {
        netherlands++;
    }
    MeshRadioProfile profile {};
    CHECK_EQ(meshcore_backend_api.get_radio_profile(nullptr, RADIO_REGION_US_915, RADIO_MODULATION_LORA, netherlands, &profile), ERROR_NOT_SUPPORTED);
    CHECK_EQ(meshcore_backend_api.get_radio_profile(nullptr, RADIO_REGION_EU_868, RADIO_MODULATION_LORA, netherlands, &profile), ERROR_NONE);
    CHECK_EQ(profile.frequency, 869618000);
}

TEST_CASE("HMAC-SHA256 matches the RFC 4231 test vector") {
    const uint8_t key[] = { 'J', 'e', 'f', 'e' };
    const char* message = "what do ya want for nothing?";
    const uint8_t expected[32] = {
        0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
        0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43,
    };
    uint8_t mac[32];
    REQUIRE(meshcore_hmac_sha256(key, sizeof(key), reinterpret_cast<const uint8_t*>(message), strlen(message), mac));
    CHECK_EQ(memcmp(mac, expected, sizeof(mac)), 0);
}

TEST_CASE("every MeshCore preset can be used in the region that it selects") {
    for (size_t preset = 0; meshcore_backend_api.presets[preset] != nullptr; preset++) {
        CAPTURE(std::string(meshcore_backend_api.presets[preset]));
        // Whatever region the radio has, a preset ends up in a region that gives it a profile that lies in the region's bands
        for (int current = RADIO_REGION_EU_433; current < RADIO_REGION_COUNT; current++) {
            RadioRegion region = RADIO_REGION_UNSET;
            if (meshcore_backend_api.get_preset_region(preset, static_cast<RadioRegion>(current), &region) != ERROR_NONE) {
                FAIL("no region allows the preset");
            }
            MeshRadioProfile profile {};
            if (meshcore_backend_api.get_radio_profile(nullptr, region, RADIO_MODULATION_LORA, preset, &profile) != ERROR_NONE) {
                // The default preset only exists in some regions
                CHECK_EQ(preset, 0);
                continue;
            }
            const RadioRegionBand* bands = nullptr;
            const size_t count = radio_get_region_bands(region, &bands);
            bool fits = false;
            for (size_t i = 0; i < count; i++) {
                fits |= profile.frequency - profile.bandwidth / 2 >= bands[i].frequency_min && profile.frequency + profile.bandwidth / 2 <= bands[i].frequency_max;
            }
            CHECK(fits);
        }
    }
}

TEST_CASE("Cayenne LPP telemetry is decoded like MeshCore encodes it") {
    // Battery 3.70 V on the node's channel, a temperature of 21.5 degrees, then GPS: 52.3731, 4.8922 at 12.34 m, then padding
    const uint8_t lpp[] = {
        0x01, 0x74, 0x01, 0x72,
        0x01, 0x67, 0x00, 0xD7,
        0x02, 0x88, 0x07, 0xFD, 0xD3, 0x00, 0xBF, 0x1A, 0x00, 0x04, 0xD2,
        0x00, 0x00, 0x00,
    };
    MeshTelemetry telemetry {};
    meshcore_lpp_decode(lpp, sizeof(lpp), &telemetry);
    CHECK_EQ(telemetry.fields, MESH_TELEMETRY_BATTERY_VOLTAGE | MESH_TELEMETRY_TEMPERATURE | MESH_TELEMETRY_LOCATION | MESH_TELEMETRY_ALTITUDE);
    CHECK_EQ(telemetry.battery_millivolts, 3700u);
    CHECK_EQ(telemetry.temperature, 215);
    CHECK_EQ(telemetry.latitude, 523731000);
    CHECK_EQ(telemetry.longitude, 48922000);
    CHECK_EQ(telemetry.altitude, 12);

    // Negative coordinates, and a type of unknown size stops decoding
    const uint8_t southWest[] = { 0x01, 0x88, 0xF8, 0x02, 0x2D, 0xFF, 0x40, 0xE6, 0xFF, 0xFF, 0x9C, 0x01, 0xEE, 0x01, 0x01, 0x74, 0x01, 0x72 };
    MeshTelemetry negative {};
    meshcore_lpp_decode(southWest, sizeof(southWest), &negative);
    CHECK_EQ(negative.fields, MESH_TELEMETRY_LOCATION | MESH_TELEMETRY_ALTITUDE);
    CHECK_EQ(negative.latitude, -523731000);
    CHECK_EQ(negative.longitude, -48922000);
    CHECK_EQ(negative.altitude, -1);
}

TEST_CASE("Cayenne LPP telemetry survives an encode and decode round trip") {
    MeshTelemetry own {};
    own.fields = MESH_TELEMETRY_BATTERY_VOLTAGE | MESH_TELEMETRY_LOCATION | MESH_TELEMETRY_ALTITUDE;
    own.battery_millivolts = 4123;
    own.latitude = -337891234;
    own.longitude = 1512123456;
    own.altitude = 58;
    uint8_t lpp[32];
    const size_t length = meshcore_lpp_encode(own, lpp, sizeof(lpp));
    CHECK_EQ(length, 4u + 11u);
    CHECK_EQ(meshcore_lpp_encode(own, lpp, 8), 0u);

    MeshTelemetry decoded {};
    meshcore_lpp_decode(lpp, length, &decoded);
    CHECK_EQ(decoded.fields, own.fields);
    CHECK_EQ(decoded.battery_millivolts, 4120u);
    CHECK_EQ(decoded.latitude, -337891000);
    CHECK_EQ(decoded.longitude, 1512123000);
    CHECK_EQ(decoded.altitude, 58);
}

TEST_CASE("Cayenne LPP location without altitude decodes without altitude") {
    MeshTelemetry own {};
    own.fields = MESH_TELEMETRY_LOCATION;
    own.latitude = 520000000;
    own.longitude = 45000000;
    uint8_t lpp[32];
    const size_t length = meshcore_lpp_encode(own, lpp, sizeof(lpp));
    REQUIRE_GT(length, 0u);
    MeshTelemetry decoded {};
    meshcore_lpp_decode(lpp, length, &decoded);
    CHECK_EQ(decoded.fields, MESH_TELEMETRY_LOCATION);
}
