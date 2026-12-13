// SPDX-License-Identifier: Apache-2.0
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <tactility/driver.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/drivers/esp32_sleep.h>
#include <tactility/error_esp32.h>
#include <tactility/log.h>

#define TAG "esp32_sleep"
#define GET_CONFIG(device) (static_cast<const Esp32SleepConfig*>((device)->config))

static constexpr TickType_t RELEASE_TIMEOUT = pdMS_TO_TICKS(2000);
static constexpr TickType_t RELEASE_POLL_INTERVAL = pdMS_TO_TICKS(10);

extern "C" {

extern Driver esp32_gpio_driver;

static bool is_active_low(const GpioPinSpec& spec) {
    return (spec.flags & GPIO_FLAG_ACTIVE_LOW) != 0;
}

static bool any_pin_active(const Esp32SleepConfig* config) {
    for (uint8_t i = 0; i < config->wakeup_gpios_count; i++) {
        const auto& spec = config->wakeup_gpios[i];
        bool physical_high = gpio_get_level(static_cast<gpio_num_t>(spec.pin)) != 0;
        if (physical_high != is_active_low(spec)) {
            return true;
        }
    }
    return false;
}

static error_t validate_config(const Esp32SleepConfig* config) {
    if (config->wakeup_gpios_count == 0) {
        return ERROR_NONE;
    }
    bool active_low = is_active_low(config->wakeup_gpios[0]);
    for (uint8_t i = 0; i < config->wakeup_gpios_count; i++) {
        const auto& spec = config->wakeup_gpios[i];
        if (device_get_driver(spec.gpio_controller) != &esp32_gpio_driver) {
            LOG_E(TAG, "Wakeup pins must be pins of the ESP32 itself");
            return ERROR_NOT_SUPPORTED;
        }
        if (!esp_sleep_is_valid_wakeup_gpio(static_cast<gpio_num_t>(spec.pin))) {
            LOG_E(TAG, "GPIO %d can't wake from deep sleep", (int)spec.pin);
            return ERROR_NOT_SUPPORTED;
        }
        if (is_active_low(spec) != active_low) {
            LOG_E(TAG, "Wakeup pins must share the same active level");
            return ERROR_NOT_SUPPORTED;
        }
    }
#if CONFIG_IDF_TARGET_ESP32
    // ESP32 EXT1 can only wake on all pins low, so active-low wakeup uses EXT0 with a single pin
    if (active_low && config->wakeup_gpios_count > 1) {
        LOG_E(TAG, "ESP32 supports only a single active-low wakeup pin");
        return ERROR_NOT_SUPPORTED;
    }
#endif
    return ERROR_NONE;
}

static error_t start_device(Device* device) {
    return validate_config(GET_CONFIG(device));
}

/** Configures the wakeup pins as inputs and waits until they are released, as sleeping while one is active wakes the system right away */
static uint64_t prepare_wakeup_pins(const Esp32SleepConfig* config) {
    uint64_t mask = 0;
    for (uint8_t i = 0; i < config->wakeup_gpios_count; i++) {
        const auto& spec = config->wakeup_gpios[i];
        auto pin = static_cast<gpio_num_t>(spec.pin);
        gpio_input_enable(pin);
        if (spec.flags & GPIO_FLAG_PULL_UP) {
            gpio_pullup_en(pin);
        }
        if (spec.flags & GPIO_FLAG_PULL_DOWN) {
            gpio_pulldown_en(pin);
        }
        mask |= 1ULL << spec.pin;
    }

    TickType_t waited = 0;
    while (any_pin_active(config) && waited < RELEASE_TIMEOUT) {
        vTaskDelay(RELEASE_POLL_INTERVAL);
        waited += RELEASE_POLL_INTERVAL;
    }
    return mask;
}

static error_t enable_timer_wakeup(uint32_t wake_after_ms) {
    if (wake_after_ms == 0) {
        return ERROR_NONE;
    }
    esp_err_t esp_error = esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(wake_after_ms) * 1000ULL);
    if (esp_error != ESP_OK) {
        LOG_E(TAG, "Failed to configure the timer wakeup: %s", esp_err_to_name(esp_error));
    }
    return esp_err_to_error(esp_error);
}

/** The interrupt type that the owner of the pin configured, as gpio_wakeup_enable() replaces it */
static gpio_int_type_t get_owner_interrupt_type(const GpioPinSpec& spec) {
    gpio_flags_t flags = 0;
    if (gpio_controller_get_flags(spec.gpio_controller, spec.pin, &flags) != ERROR_NONE) {
        return GPIO_INTR_DISABLE;
    }
    return static_cast<gpio_int_type_t>(GPIO_FLAG_INTERRUPT_FROM_OPTIONS(flags));
}

/** Sleeps with the RAM kept and returns when a wakeup pin becomes active or the time passed */
static error_t light_sleep(Device* device, uint32_t wake_after_ms) {
    const auto* config = GET_CONFIG(device);
    prepare_wakeup_pins(config);

    // The wakeup level replaces the interrupt type of the pin, so its interrupt stays masked until the type is restored.
    // The interrupt is enabled again when the owner configured one, also when the owner had masked it.
    uint8_t interrupt_types[UINT8_MAX];
    uint8_t interrupt_types_count = 0;
    error_t error = ERROR_NONE;
    for (uint8_t i = 0; i < config->wakeup_gpios_count && error == ERROR_NONE; i++) {
        const auto& spec = config->wakeup_gpios[i];
        auto pin = static_cast<gpio_num_t>(spec.pin);
        interrupt_types[interrupt_types_count++] = static_cast<uint8_t>(get_owner_interrupt_type(spec));
        gpio_intr_disable(pin);
        auto level = is_active_low(spec) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL;
        error = esp_err_to_error(gpio_wakeup_enable(pin, level));
    }
    if (error == ERROR_NONE && config->wakeup_gpios_count > 0) {
        error = esp_err_to_error(esp_sleep_enable_gpio_wakeup());
    }
    if (error == ERROR_NONE) {
        error = enable_timer_wakeup(wake_after_ms);
    }

    if (error == ERROR_NONE) {
        LOG_I(TAG, "Entering light sleep");
        error = esp_err_to_error(esp_light_sleep_start());
    } else {
        LOG_E(TAG, "Failed to configure the wakeup: %s", error_to_string(error));
    }

    for (uint8_t i = 0; i < interrupt_types_count; i++) {
        auto pin = static_cast<gpio_num_t>(config->wakeup_gpios[i].pin);
        const auto interrupt_type = static_cast<gpio_int_type_t>(interrupt_types[i]);
        gpio_wakeup_disable(pin);
        gpio_set_intr_type(pin, interrupt_type);
        if (interrupt_type != GPIO_INTR_DISABLE) {
            gpio_intr_enable(pin);
        }
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    if (error == ERROR_NONE) {
        LOG_I(TAG, "Woke up from light sleep");
    }
    return error;
}

static error_t deep_sleep(Device* device, uint32_t wake_after_ms) {
    const auto* config = GET_CONFIG(device);
    const uint64_t mask = prepare_wakeup_pins(config);

    // Digital pull resistors are powered down during deep sleep, so the RTC pulls hold the pin state
    bool needs_rtc_pulls = false;
    for (uint8_t i = 0; i < config->wakeup_gpios_count; i++) {
        const auto& spec = config->wakeup_gpios[i];
        auto pin = static_cast<gpio_num_t>(spec.pin);
        if (spec.flags & GPIO_FLAG_PULL_UP) {
            rtc_gpio_pullup_en(pin);
            needs_rtc_pulls = true;
        }
        if (spec.flags & GPIO_FLAG_PULL_DOWN) {
            rtc_gpio_pulldown_en(pin);
            needs_rtc_pulls = true;
        }
    }
    if (needs_rtc_pulls) {
        esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    }

    if (config->wakeup_gpios_count > 0) {
        bool active_low = is_active_low(config->wakeup_gpios[0]);
        esp_err_t esp_error;
#if CONFIG_IDF_TARGET_ESP32
        if (active_low) {
            esp_error = esp_sleep_enable_ext0_wakeup(static_cast<gpio_num_t>(config->wakeup_gpios[0].pin), 0);
        } else {
            esp_error = esp_sleep_enable_ext1_wakeup_io(mask, ESP_EXT1_WAKEUP_ANY_HIGH);
        }
#else
        esp_error = esp_sleep_enable_ext1_wakeup_io(mask, active_low ? ESP_EXT1_WAKEUP_ANY_LOW : ESP_EXT1_WAKEUP_ANY_HIGH);
#endif
        if (esp_error != ESP_OK) {
            LOG_E(TAG, "Failed to configure wakeup: %s", esp_err_to_name(esp_error));
            return esp_err_to_error(esp_error);
        }
    }
    const error_t timer_error = enable_timer_wakeup(wake_after_ms);
    if (timer_error != ERROR_NONE) {
        return timer_error;
    }

    LOG_I(TAG, "Entering deep sleep");
    esp_deep_sleep_start();
    return ERROR_NONE;
}

static bool supports(Device*, PowerAction action) {
    return action == POWER_ACTION_SUSPEND || action == POWER_ACTION_LIGHT_SLEEP || action == POWER_ACTION_DEEP_SLEEP;
}

static uint32_t get_wake_sources(Device* device, PowerAction) {
    return POWER_WAKE_SOURCE_TIMER | (GET_CONFIG(device)->wakeup_gpios_count > 0 ? POWER_WAKE_SOURCE_PIN : 0);
}

/** A pin takes precedence over the timer when both woke the system, as it means that the user did something */
static PowerWakeCause get_wake_cause(Device*) {
    constexpr uint32_t PIN_CAUSES = BIT(ESP_SLEEP_WAKEUP_EXT0) | BIT(ESP_SLEEP_WAKEUP_EXT1) | BIT(ESP_SLEEP_WAKEUP_GPIO);
    const uint32_t causes = esp_sleep_get_wakeup_causes() & ~BIT(ESP_SLEEP_WAKEUP_UNDEFINED);
    if (causes & PIN_CAUSES) {
        return POWER_WAKE_CAUSE_PIN;
    }
    if (causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) {
        return POWER_WAKE_CAUSE_TIMER;
    }
    return causes != 0 ? POWER_WAKE_CAUSE_OTHER : POWER_WAKE_CAUSE_NONE;
}

static error_t request(Device* device, PowerAction action, uint32_t wake_after_ms) {
    // Without wakeup pins only the timer can end a sleep
    if (wake_after_ms == 0 && GET_CONFIG(device)->wakeup_gpios_count == 0) {
        return ERROR_NOT_SUPPORTED;
    }
    switch (action) {
        case POWER_ACTION_SUSPEND:
        case POWER_ACTION_LIGHT_SLEEP:
            return light_sleep(device, wake_after_ms);
        case POWER_ACTION_DEEP_SLEEP:
            return deep_sleep(device, wake_after_ms);
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

static const PowerControllerApi esp32_sleep_api = {
    .supports = supports,
    .request = request,
    .get_wake_sources = get_wake_sources,
    .get_wake_cause = get_wake_cause
};

Driver esp32_sleep_driver = {
    .name = "esp32_sleep",
    .compatible = (const char*[]) { "espressif,esp32-sleep", nullptr },
    .start_device = start_device,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &esp32_sleep_api,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr
};

} // extern "C"
