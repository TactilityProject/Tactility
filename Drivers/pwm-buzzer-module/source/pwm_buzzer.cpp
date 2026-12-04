// SPDX-License-Identifier: Apache-2.0
#include <drivers/pwm_buzzer.h>

#include <tactility/device.h>
#include <tactility/drivers/buzzer.h>
#include <tactility/drivers/pwm.h>
#include <tactility/log.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>

#define TAG "PwmBuzzer"
#define GET_CONFIG(device) (static_cast<const PwmBuzzerConfig*>((device)->config))

namespace {

constexpr uint32_t MIN_FREQUENCY_HZ = 20;
constexpr uint32_t MAX_FREQUENCY_HZ = 40000;

error_t play(Device* device, const BuzzerNote* notes, size_t count) {
    if (notes == nullptr && count != 0) {
        return ERROR_INVALID_ARGUMENT;
    }

    const auto* config = GET_CONFIG(device);
    auto* pwm = config->pwm;
    const uint32_t duty_percent = config->duty_percent;

    device_lock(device);

    for (size_t i = 0; i < count; i++) {
        const BuzzerNote& note = notes[i];

        if (note.frequency_hz == 0 || note.duration_ms == 0) {
            pwm_set_duty(pwm, 0);
            if (note.duration_ms > 0) {
                vTaskDelay(pdMS_TO_TICKS(note.duration_ms));
            }
            continue;
        }

        const uint32_t frequency = std::clamp<uint32_t>(
            note.frequency_hz,
            MIN_FREQUENCY_HZ,
            MAX_FREQUENCY_HZ
        );
        const uint32_t period_ns = 1000000000U / frequency;
        const uint32_t duty_ns = static_cast<uint32_t>(
            (static_cast<uint64_t>(period_ns) * duty_percent) / 100U
        );

        // Keep the channel enabled for the whole sequence. Disabling it after every note
        // releases the GPIO and makes the next ledc_channel_config() fail with
        // "GPIO is not usable" on some ESP32-S3 builds.
        error_t error = pwm_set_period(pwm, period_ns);
        if (error == ERROR_NONE) error = pwm_set_duty(pwm, duty_ns);
        if (error != ERROR_NONE) {
            LOG_E(TAG, "note %u setup failed: %s", (unsigned)i, error_to_string(error));
            pwm_set_duty(pwm, 0);
            device_unlock(device);
            return ERROR_RESOURCE;
        }

        vTaskDelay(pdMS_TO_TICKS(note.duration_ms));
        pwm_set_duty(pwm, 0);
    }

    device_unlock(device);
    return ERROR_NONE;
}

error_t start(Device* device) {
    const auto* config = GET_CONFIG(device);
    if (config->pwm == nullptr || device_get_type(config->pwm) != &PWM_TYPE) {
        LOG_E(TAG, "PWM device is not valid");
        return ERROR_RESOURCE;
    }
    if (config->duty_percent < 1 || config->duty_percent > 99) {
        LOG_E(TAG, "duty-percent must be 1..99");
        return ERROR_INVALID_ARGUMENT;
    }

    // Configure the channel once while the pin is still free, then silence it with duty 0.
    // Reconfiguring it for every note is unreliable on ESP32-S3.
    if (pwm_enable(config->pwm) != ERROR_NONE) {
        LOG_E(TAG, "Failed to enable PWM output");
        return ERROR_RESOURCE;
    }
    pwm_set_duty(config->pwm, 0);
    return ERROR_NONE;
}

error_t stop(Device* device) {
    const auto* config = GET_CONFIG(device);
    pwm_disable(config->pwm);
    return ERROR_NONE;
}

constexpr BuzzerApi BUZZER_API = {
    .play = play,
};

} // namespace

extern "C" {

Driver pwm_buzzer_driver = {
    .name = "pwm_buzzer",
    .compatible = (const char*[]) { "pwm-buzzer", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &BUZZER_API,
    .device_type = &BUZZER_TYPE,
    .internal = nullptr
};

} // extern "C"
