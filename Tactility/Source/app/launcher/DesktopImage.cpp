#include <Tactility/app/launcher/DesktopImage.h>
#include <Tactility/app/launcher/LauncherMode.h>

#include <generated_assets.h>

#include <lvgl/svg.h>
#include <lvgl/theme.h>

#include <tactility/log.h>
#include <tactility/memory.h>

namespace tt::app::launcher {

constexpr auto* TAG = "Launcher";
/** The tone of the darkest shade. The lightest one is the primary colour itself. */
constexpr int32_t DARK_TONE = 12;

namespace {

struct Asset {
    const uint8_t* data;
    size_t size;
};

Asset getAsset(settings::launcher::Background background) {
    using settings::launcher::Background;
    switch (background) {
        case Background::Swell:
            return { asset_background_swell_svg, asset_background_swell_svg_SIZE };
        case Background::Dunes:
            return { asset_background_dunes_svg, asset_background_dunes_svg_SIZE };
        case Background::Ripples:
            return { asset_background_ripples_svg, asset_background_ripples_svg_SIZE };
        case Background::TideLines:
            return { asset_background_tide_lines_svg, asset_background_tide_lines_svg_SIZE };
        case Background::Current:
            return { asset_background_current_svg, asset_background_current_svg_SIZE };
        default:
            return { nullptr, 0 };
    }
}

struct Job {
    const DesktopImageConfig& config;
    uint16_t* pixels;
    error_t result;
};

void rasterize(void* context) {
    auto* job = static_cast<Job*>(context);
    const Asset asset = getAsset(job->config.background);
    const lv_color_t primary = lv_color_hex(job->config.primaryColor);
    job->result = lvgl_svg_rasterize_cover_rgb565(
        reinterpret_cast<const char*>(asset.data), asset.size,
        lvgl_theme_palette_tone(primary, DARK_TONE), primary,
        job->config.width, job->config.height, job->pixels
    );
}

} // namespace

lv_image_dsc_t* createDesktopImage(const DesktopImageConfig& config) {
    if (getAsset(config.background).data == nullptr || config.width <= 0 || config.height <= 0) {
        return nullptr;
    }
    const uint32_t stride = config.width * sizeof(uint16_t);
    const uint32_t size = stride * config.height;
    // The pixels follow the descriptor
    constexpr MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    auto* image = static_cast<lv_image_dsc_t*>(memory_alloc_with_policy(sizeof(lv_image_dsc_t) + size, &policy));
    if (image == nullptr) {
        LOG_E(TAG, "No memory for the background");
        return nullptr;
    }
    auto* pixels = reinterpret_cast<uint8_t*>(image + 1);
    *image = {};
    image->header.magic = LV_IMAGE_HEADER_MAGIC;
    image->header.cf = LV_COLOR_FORMAT_RGB565;
    image->header.w = config.width;
    image->header.h = config.height;
    image->header.stride = stride;
    image->data_size = size;
    image->data = pixels;

    Job job { config, reinterpret_cast<uint16_t*>(pixels), ERROR_NONE };
    if (!runOnRasterizerTask(rasterize, &job) || job.result != ERROR_NONE) {
        LOG_E(TAG, "Failed to draw the background");
        deleteDesktopImage(image);
        return nullptr;
    }
    return image;
}

void deleteDesktopImage(lv_image_dsc_t* image) {
    memory_free(image);
}

}
