// SPDX-License-Identifier: Apache-2.0
#include <drivers/es8388.h>
#include <drivers/es8389.h>

#include <tactility/device.h>
#include <tactility/drivers/audio_codec.h>
#include <tactility/drivers/audio_codec_adapters.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/i2s_controller.h>
#include <tactility/delay.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <es8388_codec.h>
#include <es8389_codec.h>
#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>

#include <algorithm>
#include <cmath>

#define TAG "ES838x"

namespace {

constexpr uint32_t NATIVE_SAMPLE_RATE = 44100;
// The output is silent for this long while the codec settles, before sound is unmuted
constexpr uint32_t PREROLL_MS = 60;
// The output is muted for this long before the codec is closed, so the DAC doesn't power down while it's audible
constexpr uint32_t MUTE_BEFORE_CLOSE_MS = 10;
// The size of the buffers on the stack that convert between 16 and 32 bit samples
constexpr size_t CONVERT_SAMPLES = 128;

constexpr float ES8388_INPUT_GAIN_MAX_DB = 24.0f;
constexpr float ES8389_INPUT_GAIN_MAX_DB = 36.0f;

constexpr int ES8389_REG_DAC_FORMAT_MUTE = 0x40;
constexpr uint8_t ES8389_DAC_MUTE_MASK = 0x03;

struct Es838xData {
    const audio_codec_ctrl_if_t* ctrl_if = nullptr;
    const audio_codec_data_if_t* data_if = nullptr;
    const audio_codec_gpio_if_t* gpio_if = nullptr;
    const audio_codec_if_t* codec_if = nullptr;
    esp_codec_dev_handle_t codec_device = nullptr;
    bool is_es8388 = false;
    bool no_dac_ref = false;
    /** The codec is opened with 32 bit samples for a stream with 16 bit samples */
    bool is_widened = false;
    uint8_t output_volume_register = 0;
    bool is_open = false;
    /** The requested output mute state, which the codec has to be returned to after the preroll */
    bool output_muted = false;
    AudioCodecDirection open_direction = AUDIO_CODEC_DIR_BOTH;
    esp_codec_dev_sample_info_t open_sample_info = {};
    Es838xOutputCallback output_callback = nullptr;
    void* output_callback_user_data = nullptr;
};

#define GET_DATA(device) (static_cast<Es838xData*>(device_get_driver_data(device)))

// region AudioCodecApi

bool has_output(AudioCodecDirection direction) {
    return direction == AUDIO_CODEC_DIR_OUTPUT || direction == AUDIO_CODEC_DIR_BOTH;
}

// ES8388 registers of the analog output volumes: LOUT1, ROUT1, LOUT2 and ROUT2
constexpr int ES8388_REG_LOUT1_VOLUME = 0x2E;
constexpr int ES8388_REG_OUTPUT_VOLUME_COUNT = 4;
// The register range is 0x00 (-30 dB) to 0x21 (+3 dB) in steps of 1 dB, and 0x1E is 0 dB.
constexpr uint8_t ES8388_OUTPUT_VOLUME_0_DB = 0x1E;
constexpr int32_t ES8388_OUTPUT_GAIN_MIN_DB = -30;
constexpr int32_t ES8388_OUTPUT_GAIN_MAX_DB = 3;

/**
 * The codec library leaves the second output pair at -30 dB, and sets only the first to 0 dB. All pairs get the
 * gain from the devicetree instead, and the volume is set with the DAC volume.
 */
void set_analog_outputs(Es838xData* data) {
    if (!data->is_es8388) {
        return;
    }
    for (int i = 0; i < ES8388_REG_OUTPUT_VOLUME_COUNT; i++) {
        uint8_t value = data->output_volume_register;
        data->ctrl_if->write_reg(data->ctrl_if, ES8388_REG_LOUT1_VOLUME + i, 1, &value, 1);
    }
}

/** The output mute of the codec library mutes the ADC of the ES8389 instead of its DAC */
error_t set_output_mute(Es838xData* data, bool muted) {
    if (data->is_es8388) {
        return esp_codec_dev_set_out_mute(data->codec_device, muted) == ESP_CODEC_DEV_OK ? ERROR_NONE : ERROR_RESOURCE;
    }
    uint8_t value = 0;
    if (data->ctrl_if->read_reg(data->ctrl_if, ES8389_REG_DAC_FORMAT_MUTE, 1, &value, 1) != ESP_CODEC_DEV_OK) {
        return ERROR_RESOURCE;
    }
    value = muted ? (value | ES8389_DAC_MUTE_MASK) : (value & ~ES8389_DAC_MUTE_MASK);
    return data->ctrl_if->write_reg(data->ctrl_if, ES8389_REG_DAC_FORMAT_MUTE, 1, &value, 1) == ESP_CODEC_DEV_OK ? ERROR_NONE : ERROR_RESOURCE;
}

/** @return the number of bytes of 16 bit samples that were read, or a negative error code */
int read_widened(Es838xData* data, int16_t* samples, size_t size) {
    int32_t wide[CONVERT_SAMPLES];
    size_t remaining = size / sizeof(int16_t);
    size_t done = 0;
    while (remaining > 0) {
        const size_t count = std::min(remaining, CONVERT_SAMPLES);
        const int result = esp_codec_dev_read(data->codec_device, wide, static_cast<int>(count * sizeof(int32_t)));
        if (result < 0) {
            return done > 0 ? static_cast<int>(done * sizeof(int16_t)) : result;
        }
        const size_t received = static_cast<size_t>(result) / sizeof(int32_t);
        for (size_t i = 0; i < received; i++) {
            samples[done + i] = static_cast<int16_t>(wide[i] >> 16);
        }
        done += received;
        remaining -= received;
        if (received < count) {
            break;
        }
    }
    return static_cast<int>(done * sizeof(int16_t));
}

/** @return the number of bytes of 16 bit samples that were written, or a negative error code */
int write_widened(Es838xData* data, const int16_t* samples, size_t size) {
    int32_t wide[CONVERT_SAMPLES];
    size_t remaining = size / sizeof(int16_t);
    size_t done = 0;
    while (remaining > 0) {
        const size_t count = std::min(remaining, CONVERT_SAMPLES);
        for (size_t i = 0; i < count; i++) {
            wide[i] = static_cast<int32_t>(samples[done + i]) * 65536;
        }
        const int result = esp_codec_dev_write(data->codec_device, wide, static_cast<int>(count * sizeof(int32_t)));
        if (result < 0) {
            return done > 0 ? static_cast<int>(done * sizeof(int16_t)) : result;
        }
        const size_t sent = static_cast<size_t>(result) / sizeof(int32_t);
        done += sent;
        remaining -= sent;
        if (sent < count) {
            break;
        }
    }
    return static_cast<int>(done * sizeof(int16_t));
}

/**
 * The codec unmutes its DAC while opening, which is audible as a pop once the clocks and the analog output
 * start up. The output is muted while silence is clocked in, and then returned to the requested mute state.
 */
bool start_output_silently(Es838xData* data, const esp_codec_dev_sample_info_t& sample_info) {
    if (set_output_mute(data, true) != ERROR_NONE) {
        return false;
    }

    // Written in small pieces, so no memory has to be allocated
    const size_t frame_size = static_cast<size_t>(sample_info.bits_per_sample / 8) * sample_info.channel;
    size_t remaining = frame_size * (static_cast<size_t>(sample_info.sample_rate) * PREROLL_MS / 1000);
    uint8_t silence[512] = {};
    while (remaining > 0) {
        const size_t size = std::min(remaining, sizeof(silence));
        const int written = esp_codec_dev_write(data->codec_device, silence, static_cast<int>(size));
        if (written <= 0) {
            return false;
        }
        remaining -= std::min(static_cast<size_t>(written), remaining);
    }

    if (set_output_mute(data, data->output_muted) != ERROR_NONE) {
        return false;
    }
    if (data->output_callback != nullptr) {
        data->output_callback(true, data->output_callback_user_data);
    }
    return true;
}

/** Mutes the output before the codec powers down its DAC, which would be audible otherwise */
void close_codec(Es838xData* data) {
    if (has_output(data->open_direction)) {
        if (data->output_callback != nullptr) {
            data->output_callback(false, data->output_callback_user_data);
        }
        set_output_mute(data, true);
        delay_millis(MUTE_BEFORE_CLOSE_MS);
    }
    esp_codec_dev_close(data->codec_device);
    data->is_open = false;
}

error_t open(Device* device, const struct AudioCodecStreamConfig* config) {
    auto* data = GET_DATA(device);
    if (data->codec_device == nullptr) {
        return ERROR_RESOURCE;
    }

    esp_codec_dev_sample_info_t sample_info = {
        .bits_per_sample = config->bits_per_sample,
        .channel = config->channels,
        .channel_mask = 0,
        .sample_rate = config->sample_rate,
        .mclk_multiple = 0,
    };

    if (data->is_open) {
        // open_direction == BOTH already serves INPUT-only or OUTPUT-only requests on the
        // same sample settings -- only an exact direction mismatch (e.g. requesting BOTH
        // while opened for INPUT only) needs a reopen.
        bool direction_compatible = data->open_direction == config->direction
            || data->open_direction == AUDIO_CODEC_DIR_BOTH;
        bool same_config = direction_compatible
            && data->open_sample_info.bits_per_sample == sample_info.bits_per_sample
            && data->open_sample_info.channel == sample_info.channel
            && data->open_sample_info.sample_rate == sample_info.sample_rate;
        return same_config ? ERROR_NONE : ERROR_RESOURCE;
    }

    // The ADC of the ES8389 outputs noise at 44.1 and 48 kHz with 32 bit clock cycles per frame, which 16 bit samples result in
    data->is_widened = !data->is_es8388 && data->no_dac_ref && sample_info.bits_per_sample == 16;
    esp_codec_dev_sample_info_t codec_sample_info = sample_info;
    if (data->is_widened) {
        codec_sample_info.bits_per_sample = 32;
    }

    if (esp_codec_dev_open(data->codec_device, &codec_sample_info) != ESP_CODEC_DEV_OK) {
        LOG_E(TAG, "Failed to open codec device");
        return ERROR_RESOURCE;
    }

    data->is_open = true;
    data->open_direction = config->direction;
    data->open_sample_info = sample_info;
    if (has_output(config->direction)) {
        set_analog_outputs(data);
        if (!start_output_silently(data, codec_sample_info)) {
            LOG_E(TAG, "Failed to start the output");
            close_codec(data);
            return ERROR_RESOURCE;
        }
    } else if (!data->is_es8388 && set_output_mute(data, true) != ERROR_NONE) {
        LOG_E(TAG, "Failed to mute the output");
        close_codec(data);
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

error_t close(Device* device) {
    auto* data = GET_DATA(device);
    if (data->codec_device == nullptr) {
        return ERROR_RESOURCE;
    }

    if (data->is_open) {
        close_codec(data);
    }

    return ERROR_NONE;
}

error_t read(Device* device, void* buffer, size_t size, size_t* bytes_read, TickType_t timeout) {
    (void) timeout;
    auto* data = GET_DATA(device);
    if (!data->is_open) {
        return ERROR_RESOURCE;
    }

    // esp_codec_dev_read returns the number of bytes read (>= 0) on success, or a negative
    // ESP_CODEC_DEV_* error code on failure -- it does NOT return ESP_CODEC_DEV_OK (0) for
    // a successful nonzero-length read.
    int result = data->is_widened
        ? read_widened(data, static_cast<int16_t*>(buffer), size)
        : esp_codec_dev_read(data->codec_device, buffer, (int) size);
    if (result < 0) {
        return ERROR_RESOURCE;
    }

    *bytes_read = (size_t) result;
    return ERROR_NONE;
}

error_t write(Device* device, const void* buffer, size_t size, size_t* bytes_written, TickType_t timeout) {
    (void) timeout;
    auto* data = GET_DATA(device);
    if (!data->is_open) {
        return ERROR_RESOURCE;
    }

    // esp_codec_dev_write returns the number of bytes written (>= 0) on success, or a negative
    // ESP_CODEC_DEV_* error code on failure -- it does NOT return ESP_CODEC_DEV_OK (0) for
    // a successful nonzero-length write.
    int result = data->is_widened
        ? write_widened(data, static_cast<const int16_t*>(buffer), size)
        : esp_codec_dev_write(data->codec_device, const_cast<void*>(buffer), (int) size);
    if (result < 0) {
        return ERROR_RESOURCE;
    }

    *bytes_written = (size_t) result;
    return ERROR_NONE;
}

float get_input_gain_max_db(const Es838xData* data) {
    return data->is_es8388 ? ES8388_INPUT_GAIN_MAX_DB : ES8389_INPUT_GAIN_MAX_DB;
}

error_t set_volume(Device* device, AudioCodecDirection direction, float volume_percent) {
    auto* data = GET_DATA(device);
    if (data->codec_device == nullptr) {
        return ERROR_RESOURCE;
    }

    if (volume_percent < 0.0f || volume_percent > 100.0f) {
        return ERROR_RESOURCE;
    }

    if (direction == AUDIO_CODEC_DIR_OUTPUT) {
        int volume = (int) std::lround(volume_percent);
        return (esp_codec_dev_set_out_vol(data->codec_device, volume) == ESP_CODEC_DEV_OK) ? ERROR_NONE : ERROR_RESOURCE;
    }

    if (direction == AUDIO_CODEC_DIR_INPUT) {
        float db = (volume_percent / 100.0f) * get_input_gain_max_db(data);
        return (esp_codec_dev_set_in_gain(data->codec_device, db) == ESP_CODEC_DEV_OK) ? ERROR_NONE : ERROR_RESOURCE;
    }

    return ERROR_NOT_SUPPORTED;
}

error_t get_volume(Device* device, AudioCodecDirection direction, float* volume_percent) {
    auto* data = GET_DATA(device);
    if (data->codec_device == nullptr) {
        return ERROR_RESOURCE;
    }

    if (direction == AUDIO_CODEC_DIR_OUTPUT) {
        int volume = 0;
        if (esp_codec_dev_get_out_vol(data->codec_device, &volume) != ESP_CODEC_DEV_OK) {
            return ERROR_RESOURCE;
        }
        *volume_percent = (float) volume;
        return ERROR_NONE;
    }

    if (direction == AUDIO_CODEC_DIR_INPUT) {
        float db = 0.0f;
        if (esp_codec_dev_get_in_gain(data->codec_device, &db) != ESP_CODEC_DEV_OK) {
            return ERROR_RESOURCE;
        }
        *volume_percent = (db / get_input_gain_max_db(data)) * 100.0f;
        return ERROR_NONE;
    }

    return ERROR_NOT_SUPPORTED;
}

error_t set_mute(Device* device, AudioCodecDirection direction, bool muted) {
    auto* data = GET_DATA(device);
    if (data->codec_device == nullptr) {
        return ERROR_RESOURCE;
    }

    if (direction == AUDIO_CODEC_DIR_OUTPUT) {
        if (!data->is_open || !has_output(data->open_direction)) {
            // Applied when the output is opened
            data->output_muted = muted;
            // The output of the ES8389 stays muted while only the input is open
            return data->is_es8388 ? set_output_mute(data, muted) : ERROR_NONE;
        }
        const error_t error = set_output_mute(data, muted);
        if (error == ERROR_NONE) {
            data->output_muted = muted;
        }
        return error;
    }

    if (direction == AUDIO_CODEC_DIR_INPUT) {
        return (esp_codec_dev_set_in_mute(data->codec_device, muted) == ESP_CODEC_DEV_OK) ? ERROR_NONE : ERROR_RESOURCE;
    }

    return ERROR_NOT_SUPPORTED;
}

error_t get_mute(Device* device, AudioCodecDirection direction, bool* muted) {
    auto* data = GET_DATA(device);
    if (data->codec_device == nullptr) {
        return ERROR_RESOURCE;
    }

    if (direction == AUDIO_CODEC_DIR_OUTPUT) {
        if (!data->is_es8388) {
            *muted = data->output_muted;
            return ERROR_NONE;
        }
        return (esp_codec_dev_get_out_mute(data->codec_device, muted) == ESP_CODEC_DEV_OK) ? ERROR_NONE : ERROR_RESOURCE;
    }

    if (direction == AUDIO_CODEC_DIR_INPUT) {
        return (esp_codec_dev_get_in_mute(data->codec_device, muted) == ESP_CODEC_DEV_OK) ? ERROR_NONE : ERROR_RESOURCE;
    }

    return ERROR_NOT_SUPPORTED;
}

error_t get_native_channels(Device* device, AudioCodecDirection direction, uint8_t* channels) {
    (void) device;
    if (direction != AUDIO_CODEC_DIR_INPUT && direction != AUDIO_CODEC_DIR_OUTPUT) {
        return ERROR_NOT_SUPPORTED;
    }
    *channels = 2;
    return ERROR_NONE;
}

error_t get_native_sample_rate(Device* device, AudioCodecDirection direction, uint32_t* rate_hz) {
    (void) device;
    (void) direction;
    *rate_hz = NATIVE_SAMPLE_RATE;
    return ERROR_NONE;
}

error_t get_capabilities(Device* device, AudioCodecDirection* supported_directions) {
    (void) device;
    *supported_directions = AUDIO_CODEC_DIR_BOTH;
    return ERROR_NONE;
}

static const struct AudioCodecApi API = {
    .open = open,
    .close = close,
    .read = read,
    .write = write,
    .set_volume = set_volume,
    .get_volume = get_volume,
    .set_mute = set_mute,
    .get_mute = get_mute,
    .get_native_sample_rate = get_native_sample_rate,
    .get_native_channels = get_native_channels,
    .get_capabilities = get_capabilities,
    .get_input_gain_multiplier = nullptr,
};

// endregion

// region Driver lifecycle

enum class Variant { Es8388, Es8389 };

struct StartParams {
    Variant variant;
    uint8_t address;
    Device* i2s_device;
    const GpioPinSpec* pin_pa;
    bool pa_inverted;
    bool no_dac_ref;
    /** ES8388 only: the analog output gain in dB */
    int32_t output_gain_db;
};

error_t start_codec(Device* device, const StartParams& params) {
    auto* i2c_controller = device_get_parent(device);
    if (i2c_controller == nullptr || device_get_type(i2c_controller) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }

    auto* i2s_controller = params.i2s_device;
    if (i2s_controller == nullptr || device_get_type(i2s_controller) != &I2S_CONTROLLER_TYPE) {
        LOG_E(TAG, "I2S controller device is not valid");
        return ERROR_RESOURCE;
    }

    auto* data = tt::newObject<Es838xData>();
    if (data == nullptr) {
        LOG_E(TAG, "Failed to allocate driver data");
        return ERROR_RESOURCE;
    }

    data->ctrl_if = audio_codec_adapter_new_i2c_ctrl(i2c_controller, params.address);
    data->data_if = audio_codec_adapter_new_i2s_data(i2s_controller);
    if (data->ctrl_if == nullptr || data->data_if == nullptr) {
        LOG_E(TAG, "Failed to create adapters");
        goto cleanup;
    }

    if (data->ctrl_if->open(data->ctrl_if, nullptr, 0) != ESP_CODEC_DEV_OK) {
        LOG_E(TAG, "Failed to open control interface");
        goto cleanup;
    }

    if (data->data_if->open(data->data_if, nullptr, 0) != ESP_CODEC_DEV_OK) {
        LOG_E(TAG, "Failed to open data interface");
        goto cleanup;
    }

    data->is_es8388 = params.variant == Variant::Es8388;
    data->no_dac_ref = params.no_dac_ref;
    if (data->is_es8388) {
        const int32_t gain = std::clamp(params.output_gain_db, ES8388_OUTPUT_GAIN_MIN_DB, ES8388_OUTPUT_GAIN_MAX_DB);
        if (gain != params.output_gain_db) {
            LOG_W(TAG, "output-gain-db %d is out of range and set to %d", static_cast<int>(params.output_gain_db), static_cast<int>(gain));
        }
        data->output_volume_register = static_cast<uint8_t>(ES8388_OUTPUT_VOLUME_0_DB + gain);
    }
    if (params.variant == Variant::Es8388) {
        es8388_codec_cfg_t codec_config = {};
        codec_config.ctrl_if = data->ctrl_if;
        codec_config.gpio_if = nullptr;
        codec_config.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
        codec_config.master_mode = false;
        codec_config.pa_pin = -1;
        codec_config.pa_reverted = false;

        data->codec_if = es8388_codec_new(&codec_config);
    } else {
        int16_t pa_pin = -1;
        if (params.pin_pa->gpio_controller != nullptr) {
            data->gpio_if = audio_codec_adapter_new_gpio(params.pin_pa, 1);
            if (data->gpio_if == nullptr) {
                LOG_E(TAG, "Failed to create GPIO adapter for PA pin");
                goto cleanup;
            }
            pa_pin = 0;
        }

        es8389_codec_cfg_t codec_config = {};
        codec_config.ctrl_if = data->ctrl_if;
        codec_config.gpio_if = data->gpio_if;
        codec_config.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
        codec_config.master_mode = false;
        codec_config.pa_pin = pa_pin;
        codec_config.pa_reverted = params.pa_inverted;
        codec_config.use_mclk = false;
        codec_config.digital_mic = false;
        codec_config.no_dac_ref = params.no_dac_ref;

        data->codec_if = es8389_codec_new(&codec_config);
    }
    if (data->codec_if == nullptr) {
        LOG_E(TAG, "Failed to create codec interface");
        goto cleanup;
    }

    {
        esp_codec_dev_cfg_t dev_config = {
            .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
            .codec_if = data->codec_if,
            .data_if = data->data_if,
        };

        data->codec_device = esp_codec_dev_new(&dev_config);
        if (data->codec_device == nullptr) {
            LOG_E(TAG, "Failed to create codec device");
            goto cleanup;
        }
    }

    device_set_driver_data(device, data);
    return ERROR_NONE;

cleanup:
    // Mirrors stop_device's teardown order -- delete_*_if() routines close their interface
    // first, so we don't need separate ->close() calls here.
    if (data->codec_device != nullptr) {
        esp_codec_dev_delete(data->codec_device);
    }
    if (data->codec_if != nullptr) {
        audio_codec_delete_codec_if(data->codec_if);
    }
    if (data->gpio_if != nullptr) {
        audio_codec_adapter_delete_gpio(data->gpio_if);
    }
    if (data->data_if != nullptr) {
        audio_codec_delete_data_if(data->data_if);
    }
    if (data->ctrl_if != nullptr) {
        audio_codec_delete_ctrl_if(data->ctrl_if);
    }
    tt::deleteObject(data);
    return ERROR_RESOURCE;
}

error_t stop_device(Device* device) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return ERROR_NONE;
    }

    if (data->is_open) {
        close_codec(data);
    }

    if (data->codec_device != nullptr) {
        esp_codec_dev_delete(data->codec_device);
    }
    if (data->codec_if != nullptr) {
        audio_codec_delete_codec_if(data->codec_if);
    }
    if (data->gpio_if != nullptr) {
        audio_codec_adapter_delete_gpio(data->gpio_if);
    }
    if (data->data_if != nullptr) {
        audio_codec_delete_data_if(data->data_if);
    }
    if (data->ctrl_if != nullptr) {
        audio_codec_delete_ctrl_if(data->ctrl_if);
    }

    device_set_driver_data(device, nullptr);
    tt::deleteObject(data);
    return ERROR_NONE;
}

error_t start_es8388(Device* device) {
    const auto* config = static_cast<const Es8388Config*>(device->config);
    const StartParams params = { Variant::Es8388, config->address, config->i2s_device, nullptr, false, false, config->output_gain_db };
    return start_codec(device, params);
}

error_t start_es8389(Device* device) {
    const auto* config = static_cast<const Es8389Config*>(device->config);
    const StartParams params = { Variant::Es8389, config->address, config->i2s_device, &config->pin_pa, config->pa_inverted, config->no_dac_ref, 0 };
    return start_codec(device, params);
}

// endregion

} // namespace

extern "C" {

void es838x_set_output_callback(Device* device, Es838xOutputCallback callback, void* user_data) {
    auto* data = GET_DATA(device);
    if (data == nullptr) {
        return;
    }
    data->output_callback_user_data = user_data;
    data->output_callback = callback;
}

Driver es8388_driver = {
    .name = "es8388",
    .compatible = (const char*[]) { "everest,es8388", nullptr },
    .start_device = start_es8388,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &API,
    .device_type = &AUDIO_CODEC_TYPE,
    .internal = nullptr,
};

Driver es8389_driver = {
    .name = "es8389",
    .compatible = (const char*[]) { "everest,es8389", nullptr },
    .start_device = start_es8389,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &API,
    .device_type = &AUDIO_CODEC_TYPE,
    .internal = nullptr,
};

}
