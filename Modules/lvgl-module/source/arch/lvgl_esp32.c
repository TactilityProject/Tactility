// SPDX-License-Identifier: Apache-2.0
#ifdef ESP_PLATFORM

#include <esp_heap_caps.h>
#include <esp_memory_utils.h>

#include "../lock_private.h"

#include <lvgl/lvgl.h>
#include <lvgl/module.h>
#include <lvgl/devices/keyboard_private.h>
#include <jpeg_decoder.h>
#include <png_decoder.h>
#include <tactility/check.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/time.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define TAG "lvgl_esp32"

extern struct LvglModuleConfig lvgl_module_config;
extern void lvgl_devices_attach();
extern void lvgl_devices_detach();

/** The longest time between two calls of lv_timer_handler() */
#define MAX_SLEEP_MS 500

/** Given by the LVGL task when LVGL is initialized, and again when it's deinitialized */
static SemaphoreHandle_t task_done = NULL;
/** Given to make the LVGL task stop */
static SemaphoreHandle_t stop_request = NULL;
/** Read by every fopen() */
static _Atomic(TaskHandle_t) lvgl_task = NULL;

FILE* __real_fopen(const char* path, const char* mode);

/**
 * Warns about files that are opened on the LVGL task: a file access blocks the UI, and the task's stack can be in external RAM,
 * which can't be used while the flash cache is off. Linked with --wrap=fopen.
 */
FILE* __wrap_fopen(const char* path, const char* mode) {
    const TaskHandle_t task = atomic_load_explicit(&lvgl_task, memory_order_relaxed);
    if (task != NULL && xTaskGetCurrentTaskHandle() == task) {
        LOG_E(TAG, "+----------------------------------------------------------------------+");
        LOG_E(TAG, "| File opened on the LVGL task:                                        |");
        LOG_E(TAG, "| %-68s |", path);
        LOG_E(TAG, "| This might crash in the future: move file access to file_ops.        |");
        LOG_E(TAG, "+----------------------------------------------------------------------+");
    }
    return __real_fopen(path, mode);
}

static uint32_t get_millis_32(void) {
    return (uint32_t)get_millis();
}

static void lvgl_task_main(void* argument) {
    (void)argument;

    lvgl_lock();
    lv_init();
    // Without a callback, LVGL needs a timer that increments its tick
    lv_tick_set_cb(get_millis_32);
    lvgl_lock_set_running(true);
    lvgl_unlock();
    xSemaphoreGive(task_done);

    TickType_t delay = 1;
    while (xSemaphoreTake(stop_request, delay) != pdTRUE) {
        uint32_t delay_ms = 1;
        lvgl_lock();
        if (lv_display_get_default() != NULL) {
            delay_ms = lv_timer_handler();
        }
        lvgl_unlock();
        if (delay_ms > MAX_SLEEP_MS) {
            delay_ms = MAX_SLEEP_MS;
        }
        // Always sleep, so tasks with a lower priority can run
        delay = pdMS_TO_TICKS(delay_ms) + 1;
    }

    lvgl_lock();
    lvgl_lock_set_running(false);
    lv_deinit();
    lvgl_unlock();
    xSemaphoreGive(task_done);

    // The task that stops LVGL deletes this one
    vTaskSuspend(NULL);
}

error_t lvgl_arch_start() {
    if (task_done == NULL) {
        task_done = xSemaphoreCreateBinary();
    }
    if (stop_request == NULL) {
        stop_request = xSemaphoreCreateBinary();
    }
    if (task_done == NULL || stop_request == NULL) {
        return ERROR_OUT_OF_MEMORY;
    }

    // The LVGL task must not read files: its stack in external RAM can't be used while the flash cache is off
    const bool has_external_ram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
    const uint32_t stack_caps = has_external_ram ? (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : (MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT);
    const BaseType_t core = lvgl_module_config.task_affinity < 0 ? tskNO_AFFINITY : lvgl_module_config.task_affinity;
    TaskHandle_t task = NULL;
    if (xTaskCreatePinnedToCoreWithCaps(lvgl_task_main, "lvgl", lvgl_module_config.task_stack_size, NULL, lvgl_module_config.task_priority, &task, core, stack_caps) != pdPASS) {
        return ERROR_RESOURCE;
    }
    atomic_store_explicit(&lvgl_task, task, memory_order_relaxed);
    xSemaphoreTake(task_done, portMAX_DELAY);

    lvgl_lock();
    lvgl_png_decoder_init();
    lvgl_jpeg_decoder_init();
    lvgl_unlock();

    // Must exist before devices/services are attached below, since those can
    // immediately try to assign an indev to this group (e.g. USB HID input).
    lvgl_keyboard_on_start_lvgl();

    lvgl_devices_attach();

    if (lvgl_module_config.on_start) lvgl_module_config.on_start();

    return ERROR_NONE;
}

error_t lvgl_arch_stop() {
    const TaskHandle_t task = atomic_load_explicit(&lvgl_task, memory_order_relaxed);
    // It would wait for itself
    check(xTaskGetCurrentTaskHandle() != task);

    if (lvgl_module_config.on_stop) lvgl_module_config.on_stop();

    lvgl_devices_detach();

    lvgl_keyboard_on_stop_lvgl();

    xSemaphoreGive(stop_request);
    xSemaphoreTake(task_done, portMAX_DELAY);
    atomic_store_explicit(&lvgl_task, NULL, memory_order_relaxed);
    vTaskDeleteWithCaps(task);

    return ERROR_NONE;
}

#endif