#include <Tactility/TactilityConfig.h>

#if TT_FEATURE_SCREENSHOT_ENABLED

#include <app/manifest.h>

#include <tactility/file_ops.h>
#include <tactility/filesystem/fs.h>
#include <tactility/freertos/freertos.h>
#include <tactility/memory.h>
#include <tactility/paths.h>

#include <lvgl/lvgl.h>

#include <lv_screenshot.h>

#include <cstdio>

namespace tt::app::screenshot {

namespace {

constexpr TickType_t LVGL_LOCK_TIMEOUT = pdMS_TO_TICKS(1000);

struct DefaultPathJob {
    char* path;
    size_t size;
    bool success;
};

/** The default path is in the temp folder, so "tt screenshot" can pull and remove it. Runs on the file operations task. */
bool makeDefaultPath(char* out_path, size_t out_size) {
    char temp_path[FILE_MAX_PATH_STRING_LENGTH];
    if (paths_get_temp_path(temp_path, sizeof(temp_path)) != ERROR_NONE) {
        return false;
    }
    if (!directory_exists(temp_path)) {
        const error_t error = directory_make(temp_path, true);
        if (error != ERROR_NONE && error != ERROR_ALREADY_EXISTS) {
            return false;
        }
    }
    const int written = snprintf(out_path, out_size, "%s/screenshot.png", temp_path);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool getDefaultPath(char* out_path, size_t out_size) {
    DefaultPathJob job { out_path, out_size, false };
    const error_t error = file_ops_run([](void* context) {
        auto* job = static_cast<DefaultPathJob*>(context);
        job->success = makeDefaultPath(job->path, job->size);
    }, &job);
    return error == ERROR_NONE && job.success;
}

/**
 * Draws the screen into memory that isn't managed by LVGL, so it stays valid without the LVGL lock.
 * Requires the LVGL lock.
 * @return the memory of the image, or null when it fails. Release it with memory_free().
 */
void* takeSnapshot(lv_draw_buf_t* snapshot) {
    auto* screen = lv_screen_active();
    // LVGL can run without a display
    if (screen == nullptr) {
        return nullptr;
    }
    lv_obj_update_layout(screen);
    const uint32_t width = lv_obj_get_width(screen);
    const uint32_t height = lv_obj_get_height(screen);
    // LVGL aligns the start of the buffer, and the allocator can require a multiple of the alignment
    const uint32_t size = LV_ROUND_UP(lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB888) * height, LV_DRAW_BUF_ALIGN);
    const MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = LV_DRAW_BUF_ALIGN };
    void* data = memory_alloc_with_policy(size, &policy);
    if (data != nullptr &&
        (lv_draw_buf_init(snapshot, width, height, LV_COLOR_FORMAT_RGB888, LV_STRIDE_AUTO, data, size) != LV_RESULT_OK ||
         lv_snapshot_take_to_draw_buf(screen, LV_COLOR_FORMAT_RGB888, snapshot) != LV_RESULT_OK)) {
        memory_free(data);
        data = nullptr;
    }
    return data;
}

int32_t main(int argc, char* argv[]) {
    if (argc > 2 || (argc == 2 && argv[1][0] != '/')) {
        printf("usage: screenshot [absolute path of the .png file]\n");
        return 1;
    }

    char path[FILE_MAX_PATH_STRING_LENGTH];
    if (argc == 2) {
        snprintf(path, sizeof(path), "%s", argv[1]);
    } else if (!getDefaultPath(path, sizeof(path))) {
        printf("screenshot: no storage available\n");
        return 1;
    }

    if (!lvgl_try_lock(LVGL_LOCK_TIMEOUT)) {
        printf("screenshot: the display is busy\n");
        return 1;
    }
    lv_draw_buf_t snapshot {};
    void* data = takeSnapshot(&snapshot);
    lvgl_unlock();
    if (data == nullptr) {
        printf("screenshot: failed to draw the screen\n");
        return 1;
    }

    const bool success = lv_screenshot_save(&snapshot, LV_100ASK_SCREENSHOT_SV_PNG, path);
    memory_free(data);

    if (!success) {
        printf("screenshot: failed to save %s\n", path);
        return 1;
    }
    printf("%s\n", path);
    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "screenshot",
    .name = "screenshot",
    .category = APP_CATEGORY_SYSTEM,
    .location = { .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(main) },
    .flags = APP_MANIFEST_FLAG_HEADLESS,
    // Drawing the screen takes about 600 bytes of stack for every level of nested widgets
    .stack = { .depth = 16384, .desired_memory_capability = MEMORY_CAPABILITY_EXTERNAL },
};

} // namespace tt::app::screenshot

#endif
