#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tactility/check.h>
#include <tactility/freertos/task.h>
#include <tactility/log.h>
#include <tactility/log_queue.h>

static const auto* TAG = "Kernel";

/** The restart waits at most this long for the log to be written */
constexpr uint32_t LOG_FLUSH_TIMEOUT_MS = 100;

static void log_memory_info() {
#ifdef ESP_PLATFORM
    LOG_E(TAG, "Default memory caps:");
    LOG_E(TAG, "  Total: %" PRIu64, static_cast<uint64_t>(heap_caps_get_total_size(MALLOC_CAP_DEFAULT)));
    LOG_E(TAG, "  Free: %" PRIu64, static_cast<uint64_t>(heap_caps_get_free_size(MALLOC_CAP_DEFAULT)));
    LOG_E(TAG, "  Min free: %" PRIu64, static_cast<uint64_t>(heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT)));
    LOG_E(TAG, "Internal memory caps:");
    LOG_E(TAG, "  Total: %" PRIu64, static_cast<uint64_t>(heap_caps_get_total_size(MALLOC_CAP_INTERNAL)));
    LOG_E(TAG, "  Free: %" PRIu64, static_cast<uint64_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    LOG_E(TAG, "  Min free: %" PRIu64, static_cast<uint64_t>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)));
#endif
}

static void log_task_info() {
    const char* name = pcTaskGetName(nullptr);
    const char* safe_name = name ? name : "main";
    LOG_E(TAG, "Task: %s", safe_name);
}

/** @param[in] reason stays valid while the system crashes, also when it's on the stack of the caller */
[[noreturn]] static void crash(const char* reason) {
    if (xPortInIsrContext() == pdFALSE) {
        log_task_info();
        log_memory_info();
        log_queue_flush(LOG_FLUSH_TIMEOUT_MS);
    }
    // TODO: Add breakpoint when debugger is attached.
#ifdef ESP_PLATFORM
    esp_system_abort(reason);
#else
    exit(1);
#endif
    __builtin_unreachable();
}

extern "C" {

__attribute__((noreturn)) void __crash(void) {
    crash("System halted. Connect debugger for more info.");
}

__attribute__((noreturn)) void __check_failed(const char* message, const char* file, int line) {
    if (xPortInIsrContext() == pdFALSE) {
        LOG_E("Error", "Check failed: %s\n\tat %s:%d", message, file, line);
    }
    const char* separator = strrchr(file, '/');
    char reason[128];
    // The location comes first, as the message can be cut off
    snprintf(reason, sizeof(reason), "Check failed at %s:%d: %s", separator != nullptr ? separator + 1 : file, line, message);
    crash(reason);
}

}
