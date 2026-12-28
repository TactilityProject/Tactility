// SPDX-License-Identifier: Apache-2.0
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/buzzer.h>
#include <tactility/module.h>

#include <drivers/sticky_display.h>
#include <drivers/sticky_power.h>

#include <esp_sleep.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

extern "C" {

extern Driver sticky_display_driver;
extern Driver sticky_power_driver;
extern Driver sticky_power_controller_driver;

// The factory firmware contains this RTTTL confirmation motif:
//   ok:d=16,o=6,b=140:c,e,g
// At 140 BPM a 16th note is ~107 ms; octave 6 is C6/E6/G6.
inline constexpr BuzzerNote STARTUP[] = {
    { 1046, 107 }, // C6
    { 1318, 107 }, // E6
    { 1568, 107 }, // G6
};

static void startup_tune_task(void*) {
    // The board module starts before the devicetree, so wait for the buzzer device to come up.
    for (int i = 0; i < 50; i++) {
        Device* buzzer = nullptr;
        if (device_get_first_by_compatible("pwm-buzzer", &buzzer) == ERROR_NONE) {
            if (device_is_ready(buzzer)) {
                buzzer_play(
                    buzzer,
                    STARTUP,
                    sizeof(STARTUP) / sizeof(STARTUP[0])
                );
                device_put(buzzer);
                break;
            }
            device_put(buzzer);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    vTaskDelete(nullptr);
}

static error_t start() {
    // Release the holds left by the previous deep sleep and keep the power latch alive
    // before any devicetree device (in particular the gpio-hogs) starts.
    sticky_power_board_init();

    // Play the factory confirmation motif on a cold boot, but not on every deep-sleep wake.
    if (esp_sleep_get_wakeup_causes() & (1U << ESP_SLEEP_WAKEUP_UNDEFINED)) {
        xTaskCreate(startup_tune_task, "sticky_tune", 4096, nullptr, 1, nullptr);
    }
    return ERROR_NONE;
}

static Driver* const sticky_drivers[] = {
    &sticky_display_driver,
    &sticky_power_driver,
    &sticky_power_controller_driver,
    nullptr
};

Module seeed_reterminal_sticky_module = {
    .name = "seeed-reterminal-sticky",
    .start = start,
    .stop = nullptr,
    .drivers = sticky_drivers,
    .symbols = nullptr,
    .internal = nullptr
};

} // extern "C"
