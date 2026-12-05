// SPDX-License-Identifier: Apache-2.0
#include <drivers/pwm_buzzer.h>

#include <tactility/device.h>
#include <tactility/drivers/buzzer.h>
#include <tactility/drivers/pwm.h>
#include <tactility/log.h>

#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>

#define TAG "PwmBuzzer"
#define GET_CONFIG(device) (static_cast<const PwmBuzzerConfig*>((device)->config))
#define GET_DATA(device) (static_cast<PwmBuzzerInternal*>(device_get_driver_data(device)))

namespace {

constexpr uint32_t MIN_FREQUENCY_HZ = 20;
constexpr uint32_t MAX_FREQUENCY_HZ = 40000;
constexpr uint32_t STOP_CHECK_INTERVAL_MS = 10;

struct PwmBuzzerInternal {
    Device* device = nullptr;
    TaskHandle_t task = nullptr;
    SemaphoreHandle_t mutex = nullptr;
    SemaphoreHandle_t wake = nullptr;
    BuzzerNote* notes = nullptr;
    size_t count = 0;
    std::atomic<bool> playing { false };
    std::atomic<bool> stop_requested { false };
    std::atomic<bool> exit_requested { false };
    std::atomic<bool> task_exited { false };
};

bool delay_interruptible(PwmBuzzerInternal* internal, uint32_t duration_ms) {
    while (duration_ms > 0) {
        if (internal->stop_requested.load(std::memory_order_acquire)) {
            return false;
        }
        const uint32_t chunk = std::min(duration_ms, STOP_CHECK_INTERVAL_MS);
        vTaskDelay(pdMS_TO_TICKS(chunk));
        duration_ms -= chunk;
    }
    return !internal->stop_requested.load(std::memory_order_acquire);
}

void set_silent(Device* device) {
    const auto* config = GET_CONFIG(device);
    device_lock(device);
    pwm_set_duty(config->pwm, 0);
    device_unlock(device);
}

void play_sequence(PwmBuzzerInternal* internal) {
    Device* device = internal->device;
    const auto* config = GET_CONFIG(device);
    auto* pwm = config->pwm;
    const uint32_t duty_percent = config->duty_percent;

    for (size_t i = 0; i < internal->count; i++) {
        if (internal->stop_requested.load(std::memory_order_acquire)) {
            break;
        }

        const BuzzerNote& note = internal->notes[i];
        if (note.frequency_hz == 0 || note.duration_ms == 0) {
            set_silent(device);
            if (note.duration_ms > 0 && !delay_interruptible(internal, note.duration_ms)) {
                break;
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

        error_t error;
        device_lock(device);
        error = pwm_set_period(pwm, period_ns);
        if (error == ERROR_NONE) {
            error = pwm_set_duty(pwm, duty_ns);
        }
        device_unlock(device);

        if (error != ERROR_NONE) {
            LOG_E(TAG, "note %u setup failed: %s", static_cast<unsigned>(i), error_to_string(error));
            break;
        }

        if (!delay_interruptible(internal, note.duration_ms)) {
            break;
        }
        set_silent(device);
    }

    set_silent(device);
}

void buzzer_task(void* arg) {
    auto* internal = static_cast<PwmBuzzerInternal*>(arg);

    while (true) {
        xSemaphoreTake(internal->wake, portMAX_DELAY);

        if (internal->exit_requested.load(std::memory_order_acquire)) {
            break;
        }
        if (!internal->playing.load(std::memory_order_acquire)) {
            continue;
        }

        play_sequence(internal);

        xSemaphoreTake(internal->mutex, portMAX_DELAY);
        free(internal->notes);
        internal->notes = nullptr;
        internal->count = 0;
        internal->playing.store(false, std::memory_order_release);
        internal->stop_requested.store(false, std::memory_order_release);
        xSemaphoreGive(internal->mutex);
    }

    internal->task_exited.store(true, std::memory_order_release);
    vTaskDelete(nullptr);
}

error_t play(Device* device, const BuzzerNote* notes, size_t count) {
    if (notes == nullptr && count != 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (count == 0) {
        return ERROR_NONE;
    }

    auto* internal = GET_DATA(device);
    if (internal == nullptr) {
        return ERROR_RESOURCE;
    }

    // Copy the sequence: callers may pass a stack or temporary array.
    auto* copy = static_cast<BuzzerNote*>(heap_caps_malloc_prefer(
        count * sizeof(BuzzerNote),
        2,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
    ));
    if (copy == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    memcpy(copy, notes, count * sizeof(BuzzerNote));

    xSemaphoreTake(internal->mutex, portMAX_DELAY);
    if (internal->playing.load(std::memory_order_acquire)) {
        xSemaphoreGive(internal->mutex);
        free(copy);
        return ERROR_RESOURCE_BUSY;
    }
    internal->notes = copy;
    internal->count = count;
    internal->stop_requested.store(false, std::memory_order_release);
    internal->playing.store(true, std::memory_order_release);
    xSemaphoreGive(internal->mutex);

    xSemaphoreGive(internal->wake);
    return ERROR_NONE;
}

error_t stop_playback(Device* device) {
    auto* internal = GET_DATA(device);
    if (internal == nullptr) {
        return ERROR_RESOURCE;
    }
    if (!internal->playing.load(std::memory_order_acquire)) {
        return ERROR_NONE;
    }

    internal->stop_requested.store(true, std::memory_order_release);

    // The worker checks between 10 ms chunks; wait for the output to be silenced.
    const TickType_t start = xTaskGetTickCount();
    while (internal->playing.load(std::memory_order_acquire) &&
        xTaskGetTickCount() - start < pdMS_TO_TICKS(200)) {
        vTaskDelay(1);
    }
    return ERROR_NONE;
}

bool is_playing(Device* device) {
    auto* internal = GET_DATA(device);
    return internal != nullptr && internal->playing.load(std::memory_order_acquire);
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

    auto* internal = new (std::nothrow) PwmBuzzerInternal();
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    internal->device = device;
    internal->mutex = xSemaphoreCreateMutex();
    internal->wake = xSemaphoreCreateBinary();
    if (internal->mutex == nullptr || internal->wake == nullptr) {
        if (internal->mutex != nullptr) vSemaphoreDelete(internal->mutex);
        if (internal->wake != nullptr) vSemaphoreDelete(internal->wake);
        delete internal;
        return ERROR_OUT_OF_MEMORY;
    }

    // Configure the channel once while the pin is still free, then silence it with duty 0.
    // Reconfiguring it for every note is unreliable on ESP32-S3.
    if (pwm_enable(config->pwm) != ERROR_NONE) {
        LOG_E(TAG, "Failed to enable PWM output");
        vSemaphoreDelete(internal->mutex);
        vSemaphoreDelete(internal->wake);
        delete internal;
        return ERROR_RESOURCE;
    }
    pwm_set_duty(config->pwm, 0);

    device_set_driver_data(device, internal);

    if (xTaskCreate(buzzer_task, "pwm_buzzer", 3072, internal, 5, &internal->task) != pdPASS) {
        LOG_E(TAG, "Failed to create playback task");
        device_set_driver_data(device, nullptr);
        pwm_disable(config->pwm);
        vSemaphoreDelete(internal->mutex);
        vSemaphoreDelete(internal->wake);
        delete internal;
        return ERROR_OUT_OF_MEMORY;
    }

    return ERROR_NONE;
}

error_t stop(Device* device) {
    auto* internal = GET_DATA(device);
    if (internal == nullptr) {
        return ERROR_NONE;
    }

    internal->stop_requested.store(true, std::memory_order_release);
    internal->exit_requested.store(true, std::memory_order_release);
    xSemaphoreGive(internal->wake);

    while (!internal->task_exited.load(std::memory_order_acquire)) {
        vTaskDelay(1);
    }

    device_set_driver_data(device, nullptr);
    free(internal->notes);
    pwm_disable(GET_CONFIG(device)->pwm);
    vSemaphoreDelete(internal->mutex);
    vSemaphoreDelete(internal->wake);
    delete internal;
    return ERROR_NONE;
}

constexpr BuzzerApi BUZZER_API = {
    .play = play,
    .stop = stop_playback,
    .is_playing = is_playing,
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
