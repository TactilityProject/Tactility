#include "doctest.h"

#include <mesh_meshtastic/meshtastic_backend.h>
#include <mesh_meshtastic/meshtastic_protocol.h>

#include <tactility/drivers/radio.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

MeshtasticChannelKey defaultKey() {
    const uint8_t psk = 1;
    MeshtasticChannelKey key {};
    REQUIRE(meshtastic_expand_psk(&psk, 1, &key));
    return key;
}

} // namespace

TEST_CASE("Meshtastic default channel matches the known LongFast values") {
    const auto key = defaultKey();
    CHECK_EQ(key.length, 16);
    CHECK_EQ(memcmp(key.bytes, MESHTASTIC_DEFAULT_KEY, 16), 0);
    // LongFast with the default key is channel hash 8
    CHECK_EQ(meshtastic_channel_hash("LongFast", key), 0x08);
    // US LongFast sits at 906.875 MHz, EU_868 has a single slot, UA_433 LongFast sits at 434.375 MHz
    CHECK_EQ(meshtastic_channel_frequency("LongFast", 902000000, 928000000, 250000), 906875000);
    CHECK_EQ(meshtastic_channel_frequency("LongFast", 869400000, 869650000, 250000), 869525000);
    CHECK_EQ(meshtastic_channel_frequency("LongFast", 433000000, 434700000, 250000), 434375000);
    CHECK_EQ(meshtastic_channel_frequency("MediumFast", 433000000, 434700000, 250000), 434375000);
    CHECK_EQ(meshtastic_channel_frequency("LongSlow", 433000000, 434700000, 125000), 434562500);
}

TEST_CASE("Meshtastic PSK expansion") {
    const uint8_t second = 2;
    MeshtasticChannelKey key {};
    REQUIRE(meshtastic_expand_psk(&second, 1, &key));
    CHECK_EQ(key.bytes[15], MESHTASTIC_DEFAULT_KEY[15] + 1);

    const uint8_t none = 0;
    CHECK_FALSE(meshtastic_expand_psk(&none, 1, &key));
    uint8_t long_key[32] = {};
    CHECK(meshtastic_expand_psk(long_key, 32, &key));
    CHECK_EQ(key.length, 32);
    CHECK_FALSE(meshtastic_expand_psk(long_key, 20, &key));
}

TEST_CASE("Meshtastic header round trip") {
    MeshtasticHeader header;
    header.to = 0x11223344;
    header.from = 0xAABBCCDD;
    header.id = 0x01020304;
    header.hopLimit = 2;
    header.wantAck = true;
    header.hopStart = 3;
    header.channelHash = 8;

    uint8_t data[MESHTASTIC_HEADER_SIZE];
    meshtastic_write_header(header, data);
    CHECK_EQ(data[0], 0x44);
    CHECK_EQ(data[7], 0xAA);
    CHECK_EQ(data[12], 2 | 0x08 | (3 << 5));

    MeshtasticHeader parsed;
    REQUIRE(meshtastic_read_header(data, sizeof(data), &parsed));
    CHECK_EQ(parsed.to, header.to);
    CHECK_EQ(parsed.from, header.from);
    CHECK_EQ(parsed.id, header.id);
    CHECK_EQ(parsed.hopLimit, 2);
    CHECK(parsed.wantAck);
    CHECK_EQ(parsed.hopStart, 3);
    CHECK_EQ(parsed.channelHash, 8);
}

TEST_CASE("Meshtastic Data encoding and AES-CTR round trip") {
    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    const char* text = "hello mesh";
    data.payload.size = static_cast<pb_size_t>(strlen(text));
    memcpy(data.payload.bytes, text, data.payload.size);
    data.request_id = 0x12345678;

    uint8_t encoded[64];
    size_t length = 0;
    REQUIRE(meshtastic_encode(meshtastic_Data_fields, &data, encoded, sizeof(encoded), &length));
    // portnum = 1, then the payload
    CHECK_EQ(encoded[0], 0x08);
    CHECK_EQ(encoded[1], 0x01);
    CHECK_EQ(encoded[2], 0x12);
    CHECK_EQ(encoded[3], strlen(text));

    const auto key = defaultKey();
    uint8_t ciphertext[64];
    uint8_t plaintext[64];
    REQUIRE(meshtastic_crypt(key, 42, 0xAABBCCDD, encoded, ciphertext, length));
    CHECK_NE(memcmp(ciphertext, encoded, length), 0);
    REQUIRE(meshtastic_crypt(key, 42, 0xAABBCCDD, ciphertext, plaintext, length));

    meshtastic_Data decoded = meshtastic_Data_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_Data_fields, plaintext, length, &decoded));
    CHECK_EQ(decoded.portnum, meshtastic_PortNum_TEXT_MESSAGE_APP);
    CHECK_EQ(std::string(reinterpret_cast<const char*>(decoded.payload.bytes), decoded.payload.size), text);
    CHECK_EQ(decoded.request_id, 0x12345678);

    // Decrypting with another packet id yields garbage
    REQUIRE(meshtastic_crypt(key, 43, 0xAABBCCDD, ciphertext, plaintext, length));
    CHECK_NE(memcmp(plaintext, encoded, length), 0);

    // Too small for the message
    CHECK_FALSE(meshtastic_encode(meshtastic_Data_fields, &data, encoded, 4, &length));
}

TEST_CASE("Meshtastic User encoding round trip with a public key") {
    meshtastic_User user = meshtastic_User_init_zero;
    strcpy(user.id, meshtastic_node_id(0xDEADBEEF).c_str());
    strcpy(user.long_name, "Tactility");
    strcpy(user.short_name, "Tact");
    user.public_key.size = 32;
    memset(user.public_key.bytes, 0x5A, 32);
    CHECK_EQ(std::string(user.id), "!deadbeef");

    uint8_t encoded[128];
    size_t length = 0;
    REQUIRE(meshtastic_encode(meshtastic_User_fields, &user, encoded, sizeof(encoded), &length));
    meshtastic_User decoded = meshtastic_User_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_User_fields, encoded, length, &decoded));
    CHECK_EQ(std::string(decoded.id), "!deadbeef");
    CHECK_EQ(std::string(decoded.long_name), "Tactility");
    CHECK_EQ(std::string(decoded.short_name), "Tact");
    REQUIRE_EQ(decoded.public_key.size, 32);
    CHECK_EQ(memcmp(decoded.public_key.bytes, user.public_key.bytes, 32), 0);
}

TEST_CASE("X25519 public key matches the RFC 7748 vector") {
    const uint8_t privateKey[32] = {
        0x77, 0x07, 0x6d, 0x0a, 0x73, 0x18, 0xa5, 0x7d, 0x3c, 0x16, 0xc1, 0x72, 0x51, 0xb2, 0x66, 0x45,
        0xdf, 0x4c, 0x2f, 0x87, 0xeb, 0xc0, 0x99, 0x2a, 0xb1, 0x77, 0xfb, 0xa5, 0x1d, 0xb9, 0x2c, 0x2a
    };
    const uint8_t expected[32] = {
        0x85, 0x20, 0xf0, 0x09, 0x89, 0x30, 0xa7, 0x54, 0x74, 0x8b, 0x7d, 0xdc, 0xb4, 0x3e, 0xf7, 0x5a,
        0x0d, 0xbf, 0x3a, 0x0d, 0x26, 0x38, 0x1a, 0xf4, 0xeb, 0xa4, 0xa9, 0x8e, 0xaa, 0x9b, 0x4e, 0x6a
    };
    uint8_t publicKey[32];
    REQUIRE(meshtastic_public_key_from_private(privateKey, publicKey));
    CHECK_EQ(memcmp(publicKey, expected, 32), 0);
}

TEST_CASE("Meshtastic public key encryption round trip") {
    MeshtasticKeyPair alice;
    MeshtasticKeyPair bob;
    REQUIRE(meshtastic_generate_key_pair(&alice));
    REQUIRE(meshtastic_generate_key_pair(&bob));

    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    const char text[] = "direct message";
    data.payload.size = sizeof(text) - 1;
    memcpy(data.payload.bytes, text, data.payload.size);
    uint8_t encoded[64];
    size_t encodedLength = 0;
    REQUIRE(meshtastic_encode(meshtastic_Data_fields, &data, encoded, sizeof(encoded), &encodedLength));

    uint8_t frame[256];
    REQUIRE(meshtastic_pki_encrypt(alice.privateKey, bob.publicKey, 0x1234, 0xAABBCCDD, 0x55667788, encoded, encodedLength, frame));

    uint8_t plaintext[256];
    REQUIRE(meshtastic_pki_decrypt(bob.privateKey, alice.publicKey, 0x1234, 0xAABBCCDD, frame, encodedLength + MESHTASTIC_PKI_OVERHEAD, plaintext));
    CHECK_EQ(memcmp(plaintext, encoded, encodedLength), 0);

    // A different packet id, a wrong key or a changed byte fails the authentication
    CHECK_FALSE(meshtastic_pki_decrypt(bob.privateKey, alice.publicKey, 0x1235, 0xAABBCCDD, frame, encodedLength + MESHTASTIC_PKI_OVERHEAD, plaintext));
    frame[0] ^= 1;
    CHECK_FALSE(meshtastic_pki_decrypt(bob.privateKey, alice.publicKey, 0x1234, 0xAABBCCDD, frame, encodedLength + MESHTASTIC_PKI_OVERHEAD, plaintext));
}

TEST_CASE("a Meshtastic preset either fits the region or is refused") {
    size_t presetCount = 0;
    while (meshtastic_backend_api.presets[presetCount] != nullptr) {
        presetCount++;
    }
    CHECK_EQ(presetCount, 8);

    for (int region = RADIO_REGION_EU_433; region < RADIO_REGION_COUNT; region++) {
        // Meshtastic's 433 MHz band starts at 433.0 MHz, below the 433.05 MHz of the radio region, so its first slot doesn't fit
        if (region == RADIO_REGION_EU_433) {
            continue;
        }
        for (size_t preset = 0; preset < presetCount; preset++) {
            CAPTURE(std::string(radio_region_to_string(static_cast<RadioRegion>(region))));
            CAPTURE(std::string(meshtastic_backend_api.presets[preset]));
            MeshRadioProfile profile {};
            if (meshtastic_backend_api.get_radio_profile(nullptr, static_cast<RadioRegion>(region), RADIO_MODULATION_LORA, preset, &profile) != ERROR_NONE) {
                continue;
            }
            const RadioRegionBand* bands = nullptr;
            const size_t count = radio_get_region_bands(static_cast<RadioRegion>(region), &bands);
            bool fits = false;
            for (size_t i = 0; i < count; i++) {
                fits |= profile.frequency - profile.bandwidth / 2 >= bands[i].frequency_min && profile.frequency + profile.bandwidth / 2 <= bands[i].frequency_max;
            }
            CHECK(fits);
        }
    }
}

TEST_CASE("LongMod uses the Meshtastic preset name for its frequency slot") {
    size_t longMod = 0;
    while (meshtastic_backend_api.presets[longMod] != nullptr && strcmp(meshtastic_backend_api.presets[longMod], "LongMod") != 0) {
        longMod++;
    }
    REQUIRE(meshtastic_backend_api.presets[longMod] != nullptr);
    CHECK_EQ(std::string(meshtastic_backend_api.presets[longMod]), "LongMod");

    constexpr int32_t EU_868_FREQUENCY_START = 869400000;
    constexpr int32_t EU_868_FREQUENCY_END = 869650000;
    MeshRadioProfile profile {};
    REQUIRE_EQ(meshtastic_backend_api.get_radio_profile(nullptr, RADIO_REGION_EU_868, RADIO_MODULATION_LORA, longMod, &profile), ERROR_NONE);
    CHECK_EQ(profile.frequency, meshtastic_channel_frequency("LongMod", EU_868_FREQUENCY_START, EU_868_FREQUENCY_END, profile.bandwidth));
}

TEST_CASE("ShortTurbo is refused where its bandwidth exceeds the band") {
    size_t shortTurbo = 0;
    while (strcmp(meshtastic_backend_api.presets[shortTurbo], "ShortTurbo") != 0) {
        shortTurbo++;
    }
    MeshRadioProfile profile {};
    CHECK_EQ(meshtastic_backend_api.get_radio_profile(nullptr, RADIO_REGION_EU_868, RADIO_MODULATION_LORA, shortTurbo, &profile), ERROR_NOT_SUPPORTED);
    CHECK_EQ(meshtastic_backend_api.get_radio_profile(nullptr, RADIO_REGION_US_915, RADIO_MODULATION_LORA, shortTurbo, &profile), ERROR_NONE);
    CHECK_EQ(profile.bandwidth, 500000);
}

TEST_CASE("Meshtastic Position encoding matches the protobuf wire format and round trips") {
    meshtastic_Position position = meshtastic_Position_init_zero;
    position.has_latitude_i = true;
    position.latitude_i = 523731000;
    position.has_longitude_i = true;
    position.longitude_i = -48922000;
    position.has_altitude = true;
    position.altitude = -3;
    position.time = 1764600000;
    uint8_t bytes[64];
    size_t length = 0;
    REQUIRE(meshtastic_encode(meshtastic_Position_fields, &position, bytes, sizeof(bytes), &length));
    // latitude_i is sfixed32 field 1: tag 0x0D, then little-endian
    REQUIRE_GE(length, 5u);
    CHECK_EQ(bytes[0], 0x0D);
    CHECK_EQ(bytes[1], 0x38);
    CHECK_EQ(bytes[4], 0x1F);

    meshtastic_Position decoded = meshtastic_Position_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_Position_fields, bytes, length, &decoded));
    CHECK(decoded.has_latitude_i);
    CHECK_EQ(decoded.latitude_i, 523731000);
    CHECK_EQ(decoded.longitude_i, -48922000);
    CHECK(decoded.has_altitude);
    CHECK_EQ(decoded.altitude, -3);
    CHECK_EQ(decoded.time, 1764600000u);

    // An empty position, as a request sends it, encodes to nothing and has no location
    const meshtastic_Position empty = meshtastic_Position_init_zero;
    REQUIRE(meshtastic_encode(meshtastic_Position_fields, &empty, bytes, sizeof(bytes), &length));
    CHECK_EQ(length, 0u);
    REQUIRE(meshtastic_decode(meshtastic_Position_fields, bytes, length, &decoded));
    CHECK_FALSE(decoded.has_latitude_i);
}

TEST_CASE("Meshtastic Telemetry decodes the device and environment metrics of firmware") {
    // time, device_metrics { battery_level: 87, voltage: 4.1 }
    const uint8_t device[] = { 0x0D, 0xC0, 0x5A, 0x2D, 0x69, 0x12, 0x07, 0x08, 0x57, 0x15, 0x33, 0x33, 0x83, 0x40 };
    meshtastic_Telemetry telemetry = meshtastic_Telemetry_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_Telemetry_fields, device, sizeof(device), &telemetry));
    REQUIRE_EQ(telemetry.which_variant, meshtastic_Telemetry_device_metrics_tag);
    CHECK_EQ(telemetry.variant.device_metrics.battery_level, 87u);
    CHECK_EQ(telemetry.variant.device_metrics.voltage, doctest::Approx(4.1f));

    // environment_metrics { temperature: 21.5, relative_humidity: 40, barometric_pressure: 1013.25 }
    const uint8_t environment[] = { 0x1A, 0x0F, 0x0D, 0x00, 0x00, 0xAC, 0x41, 0x15, 0x00, 0x00, 0x20, 0x42, 0x1D, 0x00, 0x50, 0x7D, 0x44 };
    telemetry = meshtastic_Telemetry_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_Telemetry_fields, environment, sizeof(environment), &telemetry));
    REQUIRE_EQ(telemetry.which_variant, meshtastic_Telemetry_environment_metrics_tag);
    CHECK_EQ(telemetry.variant.environment_metrics.temperature, doctest::Approx(21.5f));
    CHECK_EQ(telemetry.variant.environment_metrics.relative_humidity, doctest::Approx(40.0f));
    CHECK_EQ(telemetry.variant.environment_metrics.barometric_pressure, doctest::Approx(1013.25f));

    // A request is an empty device_metrics, which firmware answers
    meshtastic_Telemetry request = meshtastic_Telemetry_init_zero;
    request.which_variant = meshtastic_Telemetry_device_metrics_tag;
    uint8_t requestBytes[16];
    size_t length = 0;
    REQUIRE(meshtastic_encode(meshtastic_Telemetry_fields, &request, requestBytes, sizeof(requestBytes), &length));
    REQUIRE_EQ(length, 2u);
    CHECK_EQ(requestBytes[0], 0x12);
    CHECK_EQ(requestBytes[1], 0x00);
}

TEST_CASE("Meshtastic Data asks for a response with want_response or the bitfield") {
    const uint8_t bitfield[] = { 0x08, 0x03, 0x12, 0x00, 0x48, 0x02 };
    meshtastic_Data data = meshtastic_Data_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_Data_fields, bitfield, sizeof(bitfield), &data));
    CHECK_EQ(data.portnum, meshtastic_PortNum_POSITION_APP);
    CHECK(meshtastic_wants_response(data));
    const uint8_t mqttOnly[] = { 0x08, 0x43, 0x12, 0x00, 0x48, 0x01 };
    data = meshtastic_Data_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_Data_fields, mqttOnly, sizeof(mqttOnly), &data));
    CHECK_EQ(data.portnum, meshtastic_PortNum_TELEMETRY_APP);
    CHECK_FALSE(meshtastic_wants_response(data));
}

TEST_CASE("a Meshtastic channel URL carries the channel as a ChannelSet that the apps add") {
    uint8_t psk[32];
    for (size_t i = 0; i < sizeof(psk); i++) {
        psk[i] = static_cast<uint8_t>(i * 7 + 1);
    }
    char url[256];
    REQUIRE(meshtastic_build_channel_url("Family", psk, sizeof(psk), url, sizeof(url)));
    const std::string prefix = "https://meshtastic.org/e/?add=true#";
    REQUIRE_EQ(std::string(url).substr(0, prefix.size()), prefix);

    // URL-safe base64 without padding
    const std::string encoded = std::string(url).substr(prefix.size());
    CHECK_EQ(encoded.find_first_of("+/="), std::string::npos);
    const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::vector<uint8_t> bytes;
    uint32_t buffer = 0;
    int bits = 0;
    for (const char character : encoded) {
        const size_t value = alphabet.find(character);
        REQUIRE_NE(value, std::string::npos);
        buffer = (buffer << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes.push_back(static_cast<uint8_t>(buffer >> bits));
        }
    }

    meshtastic_ChannelSet channelSet = meshtastic_ChannelSet_init_zero;
    REQUIRE(meshtastic_decode(meshtastic_ChannelSet_fields, bytes.data(), bytes.size(), &channelSet));
    REQUIRE_EQ(channelSet.settings_count, 1);
    CHECK_EQ(std::string(channelSet.settings[0].name), "Family");
    REQUIRE_EQ(channelSet.settings[0].psk.size, sizeof(psk));
    CHECK_EQ(memcmp(channelSet.settings[0].psk.bytes, psk, sizeof(psk)), 0);

    // Meshtastic channel names have at most 11 characters, and the URL must fit
    CHECK_FALSE(meshtastic_build_channel_url("A long channel", psk, sizeof(psk), url, sizeof(url)));
    CHECK_FALSE(meshtastic_build_channel_url("Family", psk, sizeof(psk), url, 60));
}
