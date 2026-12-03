// SPDX-License-Identifier: Apache-2.0
#include <mesh_meshcore/meshcore_lpp.h>

#include <cmath>

namespace {

enum LppType : uint8_t {
    LPP_DIGITAL_INPUT = 0,
    LPP_DIGITAL_OUTPUT = 1,
    LPP_ANALOG_INPUT = 2,
    LPP_ANALOG_OUTPUT = 3,
    LPP_GENERIC_SENSOR = 100,
    LPP_LUMINOSITY = 101,
    LPP_PRESENCE = 102,
    LPP_TEMPERATURE = 103,
    LPP_RELATIVE_HUMIDITY = 104,
    LPP_ACCELEROMETER = 113,
    LPP_BAROMETRIC_PRESSURE = 115,
    LPP_VOLTAGE = 116,
    LPP_CURRENT = 117,
    LPP_FREQUENCY = 118,
    LPP_PERCENTAGE = 120,
    LPP_ALTITUDE = 121,
    LPP_CONCENTRATION = 125,
    LPP_POWER = 128,
    LPP_DISTANCE = 130,
    LPP_ENERGY = 131,
    LPP_DIRECTION = 132,
    LPP_UNIX_TIME = 133,
    LPP_GYROMETER = 134,
    LPP_COLOUR = 135,
    LPP_GPS = 136,
    LPP_SWITCH = 142,
};

/** @return the size of the value of @a type, 0 when it's unknown */
size_t valueSize(uint8_t type) {
    switch (type) {
        case LPP_DIGITAL_INPUT:
        case LPP_DIGITAL_OUTPUT:
        case LPP_PRESENCE:
        case LPP_RELATIVE_HUMIDITY:
        case LPP_PERCENTAGE:
        case LPP_SWITCH:
            return 1;
        case LPP_ANALOG_INPUT:
        case LPP_ANALOG_OUTPUT:
        case LPP_LUMINOSITY:
        case LPP_TEMPERATURE:
        case LPP_BAROMETRIC_PRESSURE:
        case LPP_VOLTAGE:
        case LPP_CURRENT:
        case LPP_ALTITUDE:
        case LPP_CONCENTRATION:
        case LPP_POWER:
        case LPP_DIRECTION:
            return 2;
        case LPP_COLOUR:
            return 3;
        case LPP_GENERIC_SENSOR:
        case LPP_FREQUENCY:
        case LPP_DISTANCE:
        case LPP_ENERGY:
        case LPP_UNIX_TIME:
            return 4;
        case LPP_ACCELEROMETER:
        case LPP_GYROMETER:
            return 6;
        case LPP_GPS:
            return 9;
        default:
            return 0;
    }
}

/** Big-endian value of @a size bytes, sign-extended when @a isSigned */
int32_t readValue(const uint8_t* data, size_t size, bool isSigned) {
    uint32_t value = 0;
    for (size_t i = 0; i < size; i++) {
        value = (value << 8) | data[i];
    }
    if (isSigned && size < 4 && (value & (1U << (size * 8 - 1))) != 0) {
        value |= ~((1U << (size * 8)) - 1);
    }
    return static_cast<int32_t>(value);
}

void writeValue(uint8_t* data, size_t size, int32_t value) {
    for (size_t i = 0; i < size; i++) {
        data[size - 1 - i] = static_cast<uint8_t>(static_cast<uint32_t>(value) >> (i * 8));
    }
}

bool isZero(const uint8_t* data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (data[i] != 0) {
            return false;
        }
    }
    return true;
}

} // namespace

void meshcore_lpp_decode(const uint8_t* data, size_t length, MeshTelemetry* telemetry) {
    size_t position = 0;
    while (position + 2 <= length && !isZero(data + position, length - position)) {
        const uint8_t channel = data[position];
        const uint8_t type = data[position + 1];
        const size_t size = valueSize(type);
        if (size == 0 || position + 2 + size > length) {
            return;
        }
        const uint8_t* value = data + position + 2;
        position += 2 + size;

        switch (type) {
            case LPP_GPS: {
                // 0.0001 degrees and 0.01 meters
                const int32_t latitude = readValue(value, 3, true);
                const int32_t longitude = readValue(value + 3, 3, true);
                if ((telemetry->fields & MESH_TELEMETRY_LOCATION) == 0 && latitude >= -900000 && latitude <= 900000 && longitude >= -1800000 && longitude <= 1800000) {
                    telemetry->latitude = latitude * 1000;
                    telemetry->longitude = longitude * 1000;
                    telemetry->fields |= MESH_TELEMETRY_LOCATION;
                    // A GPS record always has an altitude, and 0 stands for none
                    const int32_t altitude = readValue(value + 6, 3, true);
                    if ((telemetry->fields & MESH_TELEMETRY_ALTITUDE) == 0 && altitude != 0) {
                        telemetry->altitude = altitude / 100;
                        telemetry->fields |= MESH_TELEMETRY_ALTITUDE;
                    }
                }
                break;
            }
            case LPP_ALTITUDE:
                if ((telemetry->fields & MESH_TELEMETRY_ALTITUDE) == 0) {
                    telemetry->altitude = readValue(value, 2, true);
                    telemetry->fields |= MESH_TELEMETRY_ALTITUDE;
                }
                break;
            case LPP_VOLTAGE:
                if (channel == MESHCORE_LPP_CHANNEL_SELF && (telemetry->fields & MESH_TELEMETRY_BATTERY_VOLTAGE) == 0) {
                    // 0.01 V
                    telemetry->battery_millivolts = static_cast<uint32_t>(readValue(value, 2, false)) * 10;
                    telemetry->fields |= MESH_TELEMETRY_BATTERY_VOLTAGE;
                }
                break;
            case LPP_PERCENTAGE:
                if (channel == MESHCORE_LPP_CHANNEL_SELF && (telemetry->fields & MESH_TELEMETRY_BATTERY_LEVEL) == 0 && value[0] <= 100) {
                    telemetry->battery_level = value[0];
                    telemetry->fields |= MESH_TELEMETRY_BATTERY_LEVEL;
                }
                break;
            case LPP_TEMPERATURE:
                if ((telemetry->fields & MESH_TELEMETRY_TEMPERATURE) == 0) {
                    // 0.1 degrees Celsius
                    telemetry->temperature = readValue(value, 2, true);
                    telemetry->fields |= MESH_TELEMETRY_TEMPERATURE;
                }
                break;
            case LPP_RELATIVE_HUMIDITY:
                if ((telemetry->fields & MESH_TELEMETRY_HUMIDITY) == 0) {
                    // 0.5 percent
                    telemetry->humidity = static_cast<uint32_t>(value[0]) * 5;
                    telemetry->fields |= MESH_TELEMETRY_HUMIDITY;
                }
                break;
            case LPP_BAROMETRIC_PRESSURE:
                if ((telemetry->fields & MESH_TELEMETRY_PRESSURE) == 0) {
                    // 0.1 hPa
                    telemetry->pressure = static_cast<uint32_t>(readValue(value, 2, false)) * 10;
                    telemetry->fields |= MESH_TELEMETRY_PRESSURE;
                }
                break;
            default:
                break;
        }
    }
}

size_t meshcore_lpp_encode(const MeshTelemetry& telemetry, uint8_t* data, size_t capacity) {
    size_t position = 0;
    if (telemetry.fields & MESH_TELEMETRY_BATTERY_VOLTAGE) {
        if (position + 4 > capacity) {
            return 0;
        }
        data[position++] = MESHCORE_LPP_CHANNEL_SELF;
        data[position++] = LPP_VOLTAGE;
        writeValue(data + position, 2, static_cast<int32_t>(telemetry.battery_millivolts / 10));
        position += 2;
    }
    if (telemetry.fields & MESH_TELEMETRY_LOCATION) {
        if (position + 11 > capacity) {
            return 0;
        }
        data[position++] = MESHCORE_LPP_CHANNEL_SELF;
        data[position++] = LPP_GPS;
        // 0.0001 degrees and 0.01 meters, rounded to the nearest unit
        const auto toLppDegrees = [](int32_t degrees) { return static_cast<int32_t>(std::lround(degrees / 1000.0)); };
        writeValue(data + position, 3, toLppDegrees(telemetry.latitude));
        writeValue(data + position + 3, 3, toLppDegrees(telemetry.longitude));
        writeValue(data + position + 6, 3, (telemetry.fields & MESH_TELEMETRY_ALTITUDE) ? telemetry.altitude * 100 : 0);
        position += 9;
    }
    return position;
}
