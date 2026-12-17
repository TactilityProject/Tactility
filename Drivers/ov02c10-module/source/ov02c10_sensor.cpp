// SPDX-License-Identifier: Apache-2.0
// Sensor support for esp_cam_sensor, which lets esp_video find and control the sensor
#include "ov02c10_registers.h"

#include <tactility/log.h>

#include <esp_cam_sensor.h>
#include <esp_cam_sensor_detect.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iterator>

#define TAG "OV02C10"

static constexpr uint8_t SCCB_ADDRESS = 0x36;
static constexpr uint16_t CHIP_ID = 0x5602;

static constexpr uint16_t REG_STREAM = 0x0100;
static constexpr uint16_t REG_SOFTWARE_RESET = 0x0103;
static constexpr uint16_t REG_CHIP_ID_H = 0x300A;
static constexpr uint16_t REG_CHIP_ID_L = 0x300B;
static constexpr uint16_t REG_EXPOSURE_H = 0x3501;
static constexpr uint16_t REG_EXPOSURE_L = 0x3502;
static constexpr uint16_t REG_ANALOG_GAIN_H = 0x3508;
static constexpr uint16_t REG_ANALOG_GAIN_L = 0x3509;
static constexpr uint16_t REG_DIGITAL_GAIN_H = 0x350A;
static constexpr uint16_t REG_TEST_PATTERN = 0x4503;

static constexpr uint32_t FPS = 30;
static constexpr uint32_t TOTAL_LINES = 1164;
// Exposure is in lines
static constexpr uint32_t EXPOSURE_MIN = 8;
static constexpr uint32_t EXPOSURE_MAX = TOTAL_LINES - 15;
// The values in the register list
static constexpr uint32_t EXPOSURE_DEFAULT = 0x46C;
static constexpr uint32_t GAIN_INDEX_DEFAULT = 48;
// Exposure time of the camera API is in units of 100 us
static constexpr uint32_t EXPOSURE_UNITS_PER_SECOND = 10000;

// Every 16 steps double the gain: the first 64 up to 15.5x are analog, the rest adds digital gain
static constexpr size_t GAIN_STEPS_PER_DOUBLING = 16;
static constexpr size_t GAIN_ANALOG_DOUBLINGS = 4;
static constexpr size_t GAIN_COUNT = 96;

// The gain of every step, multiplied by 1000
static constexpr auto GAINS = [] {
    std::array<uint32_t, GAIN_COUNT> gains {};
    for (size_t i = 0; i < GAIN_COUNT; i++) {
        gains[i] = ((16 + i % GAIN_STEPS_PER_DOUBLING) << (i / GAIN_STEPS_PER_DOUBLING)) * 1000 / 16;
    }
    return gains;
}();

struct Ov02c10Sensor {
    esp_cam_sensor_device_t device;
    uint32_t exposure;
    uint32_t gain_index;
};

static Ov02c10Sensor* get_sensor(esp_cam_sensor_device_t* device) {
    return static_cast<Ov02c10Sensor*>(device->priv);
}

static const esp_cam_sensor_isp_info_t ISP_INFO = {
    .isp_v1_info = {
        .version = SENSOR_ISP_INFO_VERSION_DEFAULT,
        .pclk = 81666700,
        .hts = 2280,
        .vts = TOTAL_LINES,
        .exp_def = EXPOSURE_DEFAULT,
        .gain_def = GAIN_INDEX_DEFAULT,
        .tline_ns = 1000000000 / (FPS * TOTAL_LINES),
        .bayer_type = ESP_CAM_SENSOR_BAYER_GBRG,
    }
};

static esp_cam_sensor_format_t create_format() {
    esp_cam_sensor_format_t format = {};
    format.name = "MIPI_1lane_24Minput_RAW10_1288x728_30fps";
    format.format = ESP_CAM_SENSOR_PIXFORMAT_RAW10;
    format.port = ESP_CAM_SENSOR_MIPI_CSI;
    format.xclk = 24000000;
    format.width = 1288;
    format.height = 728;
    format.regs = OV02C10_REGISTERS_1288X728;
    format.regs_size = std::size(OV02C10_REGISTERS_1288X728);
    format.fps = FPS;
    format.isp_info = &ISP_INFO;
    format.mipi_info.mipi_clk = 400000000;
    format.mipi_info.lane_num = 1;
    format.mipi_info.line_sync_en = true;
    return format;
}

static const esp_cam_sensor_format_t FORMAT = create_format();

static esp_err_t read_register(esp_cam_sensor_device_t* device, uint16_t address, uint8_t* value) {
    return esp_sccb_transmit_receive_reg_a16v8(device->sccb_handle, address, value);
}

static esp_err_t write_register(esp_cam_sensor_device_t* device, uint16_t address, uint8_t value) {
    return esp_sccb_transmit_reg_a16v8(device->sccb_handle, address, value);
}

static esp_err_t reset(esp_cam_sensor_device_t* device) {
    esp_err_t error = write_register(device, REG_SOFTWARE_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    return error;
}

static esp_err_t read_chip_id(esp_cam_sensor_device_t* device, esp_cam_sensor_id_t* id) {
    uint8_t high = 0;
    uint8_t low = 0;
    esp_err_t error = read_register(device, REG_CHIP_ID_H, &high);
    if (error == ESP_OK) error = read_register(device, REG_CHIP_ID_L, &low);
    if (error == ESP_OK) id->pid = (high << 8) | low;
    return error;
}

static esp_err_t set_exposure(esp_cam_sensor_device_t* device, uint32_t lines) {
    lines = std::clamp(lines, EXPOSURE_MIN, EXPOSURE_MAX);
    esp_err_t error = write_register(device, REG_EXPOSURE_H, lines >> 8);
    if (error == ESP_OK) error = write_register(device, REG_EXPOSURE_L, lines & 0xFF);
    if (error == ESP_OK) get_sensor(device)->exposure = lines;
    return error;
}

static esp_err_t set_gain(esp_cam_sensor_device_t* device, uint32_t index) {
    index = std::min<uint32_t>(index, GAIN_COUNT - 1);
    const uint32_t doublings = index / GAIN_STEPS_PER_DOUBLING;
    const uint32_t analog_doublings = std::min<uint32_t>(doublings, GAIN_ANALOG_DOUBLINGS - 1);
    // Fixed point with 8 fractional bits
    const uint32_t analog_gain = ((16 + index % GAIN_STEPS_PER_DOUBLING) << analog_doublings) << 4;
    const uint32_t digital_gain = 1 << (doublings - analog_doublings);
    esp_err_t error = write_register(device, REG_ANALOG_GAIN_H, analog_gain >> 8);
    if (error == ESP_OK) error = write_register(device, REG_ANALOG_GAIN_L, analog_gain & 0xFF);
    if (error == ESP_OK) error = write_register(device, REG_DIGITAL_GAIN_H, digital_gain);
    if (error == ESP_OK) get_sensor(device)->gain_index = index;
    return error;
}

static uint32_t exposure_time_to_lines(uint32_t time) {
    return (time * FPS * TOTAL_LINES + EXPOSURE_UNITS_PER_SECOND / 2) / EXPOSURE_UNITS_PER_SECOND;
}

static int32_t lines_to_exposure_time(uint32_t lines) {
    return static_cast<int32_t>((lines * EXPOSURE_UNITS_PER_SECOND + FPS * TOTAL_LINES / 2) / (FPS * TOTAL_LINES));
}

static int query_para_desc(esp_cam_sensor_device_t*, esp_cam_sensor_param_desc_t* description) {
    switch (description->id) {
        case ESP_CAM_SENSOR_EXPOSURE_VAL:
            description->type = ESP_CAM_SENSOR_PARAM_TYPE_NUMBER;
            description->number.minimum = EXPOSURE_MIN;
            description->number.maximum = EXPOSURE_MAX;
            description->number.step = 1;
            description->default_value = EXPOSURE_DEFAULT;
            return ESP_OK;
        case ESP_CAM_SENSOR_EXPOSURE_US:
            description->type = ESP_CAM_SENSOR_PARAM_TYPE_NUMBER;
            description->number.minimum = lines_to_exposure_time(EXPOSURE_MIN);
            description->number.maximum = lines_to_exposure_time(EXPOSURE_MAX);
            description->number.step = 1;
            description->default_value = lines_to_exposure_time(EXPOSURE_DEFAULT);
            return ESP_OK;
        case ESP_CAM_SENSOR_GAIN:
            description->type = ESP_CAM_SENSOR_PARAM_TYPE_ENUMERATION;
            description->enumeration.count = GAINS.size();
            description->enumeration.elements = GAINS.data();
            description->default_value = GAIN_INDEX_DEFAULT;
            return ESP_OK;
        case ESP_CAM_SENSOR_GROUP_EXP_GAIN:
            description->type = ESP_CAM_SENSOR_PARAM_TYPE_U8;
            description->u8.size = sizeof(esp_cam_sensor_gh_exp_gain_t);
            return ESP_OK;
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

static int get_para_value(esp_cam_sensor_device_t* device, uint32_t id, void* value, size_t) {
    switch (id) {
        case ESP_CAM_SENSOR_EXPOSURE_VAL:
            *static_cast<uint32_t*>(value) = get_sensor(device)->exposure;
            return ESP_OK;
        case ESP_CAM_SENSOR_EXPOSURE_US:
            *static_cast<uint32_t*>(value) = lines_to_exposure_time(get_sensor(device)->exposure);
            return ESP_OK;
        case ESP_CAM_SENSOR_GAIN:
            *static_cast<uint32_t*>(value) = get_sensor(device)->gain_index;
            return ESP_OK;
        case ESP_CAM_SENSOR_GROUP_EXP_GAIN: {
            const auto* sensor = get_sensor(device);
            *static_cast<esp_cam_sensor_gh_exp_gain_t*>(value) = {
                .exposure_us = static_cast<uint32_t>(lines_to_exposure_time(sensor->exposure)),
                .exposure_val = sensor->exposure,
                .gain_index = sensor->gain_index
            };
            return ESP_OK;
        }
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }
}

static int set_para_value(esp_cam_sensor_device_t* device, uint32_t id, const void* value, size_t) {
    switch (id) {
        case ESP_CAM_SENSOR_EXPOSURE_VAL:
            return set_exposure(device, *static_cast<const uint32_t*>(value));
        case ESP_CAM_SENSOR_EXPOSURE_US:
            return set_exposure(device, exposure_time_to_lines(*static_cast<const uint32_t*>(value)));
        case ESP_CAM_SENSOR_GAIN:
            return set_gain(device, *static_cast<const uint32_t*>(value));
        case ESP_CAM_SENSOR_GROUP_EXP_GAIN: {
            const auto* group = static_cast<const esp_cam_sensor_gh_exp_gain_t*>(value);
            const uint32_t lines = group->exposure_val != 0 ? group->exposure_val : exposure_time_to_lines(group->exposure_us);
            esp_err_t error = set_exposure(device, lines);
            return error == ESP_OK ? set_gain(device, group->gain_index) : error;
        }
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

static int query_support_formats(esp_cam_sensor_device_t*, esp_cam_sensor_format_array_t* formats) {
    formats->count = 1;
    formats->format_array = &FORMAT;
    return ESP_OK;
}

static int query_support_capability(esp_cam_sensor_device_t*, esp_cam_sensor_capability_t* capability) {
    capability->fmt_raw = 1;
    return ESP_OK;
}

static int set_format(esp_cam_sensor_device_t* device, const esp_cam_sensor_format_t*) {
    esp_err_t error = reset(device);
    for (const auto& reg : OV02C10_REGISTERS_1288X728) {
        if (error != ESP_OK) break;
        error = write_register(device, reg.address, reg.value);
    }
    if (error != ESP_OK) {
        LOG_E(TAG, "Failed to write the sensor settings");
        return ESP_CAM_SENSOR_ERR_FAILED_SET_FORMAT;
    }
    device->cur_format = &FORMAT;
    get_sensor(device)->exposure = EXPOSURE_DEFAULT;
    get_sensor(device)->gain_index = GAIN_INDEX_DEFAULT;
    return ESP_OK;
}

static int get_format(esp_cam_sensor_device_t* device, esp_cam_sensor_format_t* format) {
    *format = *device->cur_format;
    return ESP_OK;
}

static int priv_ioctl(esp_cam_sensor_device_t* device, uint32_t command, void* arg) {
    switch (command) {
        case ESP_CAM_SENSOR_IOC_HW_RESET:
            return ESP_OK;
        case ESP_CAM_SENSOR_IOC_SW_RESET:
            return reset(device);
        case ESP_CAM_SENSOR_IOC_S_STREAM: {
            const bool enable = *static_cast<int*>(arg) != 0;
            esp_err_t error = write_register(device, REG_STREAM, enable ? 1 : 0);
            if (error == ESP_OK) device->stream_status = enable;
            return error;
        }
        case ESP_CAM_SENSOR_IOC_S_TEST_PATTERN:
            return write_register(device, REG_TEST_PATTERN, *static_cast<int*>(arg) != 0 ? 0x80 : 0x00);
        case ESP_CAM_SENSOR_IOC_S_REG: {
            const auto* reg = static_cast<esp_cam_sensor_reg_val_t*>(arg);
            return write_register(device, reg->regaddr, reg->value);
        }
        case ESP_CAM_SENSOR_IOC_G_REG: {
            auto* reg = static_cast<esp_cam_sensor_reg_val_t*>(arg);
            uint8_t value = 0;
            esp_err_t error = read_register(device, reg->regaddr, &value);
            if (error == ESP_OK) reg->value = value;
            return error;
        }
        case ESP_CAM_SENSOR_IOC_G_CHIP_ID:
            return read_chip_id(device, static_cast<esp_cam_sensor_id_t*>(arg));
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

static int del(esp_cam_sensor_device_t* device) {
    free(get_sensor(device));
    return ESP_OK;
}

static const esp_cam_sensor_ops_t OPS = {
    .query_para_desc = query_para_desc,
    .get_para_value = get_para_value,
    .set_para_value = set_para_value,
    .query_support_formats = query_support_formats,
    .query_support_capability = query_support_capability,
    .set_format = set_format,
    .get_format = get_format,
    .priv_ioctl = priv_ioctl,
    .del = del,
};

extern "C" esp_cam_sensor_device_t* ov02c10_detect(esp_cam_sensor_config_t* config) {
    auto* sensor = static_cast<Ov02c10Sensor*>(calloc(1, sizeof(Ov02c10Sensor)));
    if (sensor == nullptr) {
        return nullptr;
    }

    auto* device = &sensor->device;
    device->name = const_cast<char*>("OV02C10"); // Also selects the image tuning
    device->sccb_handle = config->sccb_handle;
    device->xclk_pin = config->xclk_pin;
    device->reset_pin = config->reset_pin;
    device->pwdn_pin = config->pwdn_pin;
    device->sensor_port = config->sensor_port;
    device->ops = &OPS;
    device->priv = sensor;
    device->cur_format = &FORMAT;

    if (read_chip_id(device, &device->id) != ESP_OK || device->id.pid != CHIP_ID) {
        LOG_E(TAG, "Sensor not found");
        free(sensor);
        return nullptr;
    }
    return device;
}

ESP_CAM_SENSOR_DETECT_FN(ov02c10_detect, ESP_CAM_SENSOR_MIPI_CSI, SCCB_ADDRESS) {
    auto* sensor_config = static_cast<esp_cam_sensor_config_t*>(config);
    sensor_config->sensor_port = ESP_CAM_SENSOR_MIPI_CSI;
    return ov02c10_detect(sensor_config);
}
