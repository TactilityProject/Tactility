#define L10N_APP "imageviewer"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/i18n/Localisation.h>

#include "ImageLoader.h"

#include <Tactility/app/files/SupportedFiles.h>
#include <Tactility/file/File.h>
#include <Tactility/StringUtils.h>

#include <tactility/check.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>
#include <tactility/std/vector.hpp>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/window_manager.h>

#include <lvgl/devices/indev.h>
#include <lvgl/devices/pointer.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/fonts.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/spinner.h>
#include <lvgl.h>
#include <src/misc/cache/instance/lv_image_cache.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace tt::app::imageviewer {

extern const ::AppManifest manifest;

constexpr auto* TAG = "ImageViewer";

namespace {

constexpr float MAX_ZOOM = 8.0f;
constexpr float BUTTON_ZOOM_STEP = 1.5f;
constexpr float DOUBLE_TAP_ZOOM = 2.5f;
constexpr uint32_t DOUBLE_TAP_MS = 300;
constexpr uint32_t HIDE_BARS_MS = 3000;
constexpr int32_t TAP_SLOP = 10;
constexpr lv_opa_t OVERLAY_OPA = LV_OPA_60;

struct Context {
    AppInstanceId appInstanceId = 0;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t loadBit = 0;
    uint32_t sharpenBit = 0;

    // Set before the window is created, read-only afterwards
    ::std::string folder;
    tt::std::vector<::std::string> files;
    int maxWidth = 320;
    int maxHeight = 240;
    bool hasPointer = false;
    bool multiTouch = false;

    // Guarded by the LVGL lock
    int index = 0;
    int requestedIndex = 0;
    Image* image = nullptr;
    LoadError error = LoadError::None;
    bool loading = true;
    float zoom = 1.0f;
    float centerX = 0.0f;
    float centerY = 0.0f;
    bool barsVisible = true;
    bool detailsVisible = false;

    // Gesture state, LVGL thread only
    bool pinching = false;
    bool gesturePinched = false;
    bool gestureMoved = false;
    float pinchStartDistance = 0.0f;
    float pinchStartZoom = 1.0f;
    float pinchImageX = 0.0f;
    float pinchImageY = 0.0f;
    int32_t dragX = 0;
    int32_t dragY = 0;
    uint32_t lastTapTick = 0;
    lv_point_t lastTapPoint {};

    // Widgets, null while the window is buried
    lv_obj_t* area = nullptr;
    lv_obj_t* imageWidget = nullptr;
    lv_obj_t* spinner = nullptr;
    lv_obj_t* errorBox = nullptr;
    lv_obj_t* errorTitle = nullptr;
    lv_obj_t* errorText = nullptr;
    lv_obj_t* topBar = nullptr;
    lv_obj_t* titleLabel = nullptr;
    lv_obj_t* subtitleLabel = nullptr;
    lv_obj_t* zoomBar = nullptr;
    lv_obj_t* zoomLabel = nullptr;
    lv_obj_t* previousButton = nullptr;
    lv_obj_t* nextButton = nullptr;
    lv_obj_t* details = nullptr;
    lv_obj_t* detailsList = nullptr;
    lv_obj_t* minimap = nullptr;
    lv_obj_t* minimapImage = nullptr;
    lv_obj_t* minimapView = nullptr;
    lv_timer_t* tapTimer = nullptr;
    lv_timer_t* hideTimer = nullptr;
};

::std::string currentPath(const Context& ctx, int index) {
    const auto& name = ctx.files[static_cast<size_t>(index)];
    // A relative path without a folder stays relative
    return ctx.folder.empty() ? name : ctx.folder + "/" + name;
}

/** Lists the images in the folder of the file, sorted by name, and finds the file in it */
void listFolder(Context& ctx, const ::std::string& filePath) {
    const auto separator = filePath.find_last_of('/');
    ctx.folder = separator == ::std::string::npos ? "" : filePath.substr(0, separator);
    const auto fileName = separator == ::std::string::npos ? filePath : filePath.substr(separator + 1);

    ::std::vector<dirent> entries;
    if (!ctx.folder.empty() && file::scandir(ctx.folder, entries, file::direntFilterDotEntries, nullptr) > 0) {
        for (const auto& entry : entries) {
            if (entry.d_type != file::TT_DT_DIR && files::isSupportedImageFile(entry.d_name)) {
                ctx.files.push_back(entry.d_name);
            }
        }
    }
    ::std::sort(ctx.files.begin(), ctx.files.end(), [](const ::std::string& left, const ::std::string& right) {
        return string::lowercase(left) < string::lowercase(right);
    });

    const auto found = ::std::find(ctx.files.begin(), ctx.files.end(), fileName);
    if (found == ctx.files.end()) {
        ctx.files.clear();
        ctx.files.push_back(fileName);
        ctx.index = 0;
    } else {
        ctx.index = static_cast<int>(found - ctx.files.begin());
    }
    ctx.requestedIndex = ctx.index;
}

// region Zoom and pan

int32_t areaWidth(const Context& ctx) { return lv_obj_get_content_width(ctx.area); }
int32_t areaHeight(const Context& ctx) { return lv_obj_get_content_height(ctx.area); }

/** Screen pixels per image pixel */
float displayScale(const Context& ctx) {
    return getFitScale(*ctx.image, static_cast<int>(areaWidth(ctx)), static_cast<int>(areaHeight(ctx))) * ctx.zoom;
}

/** Keeps the image on screen: centred when it's smaller than the area, edge to edge otherwise */
void clampCenter(Context& ctx, float scale) {
    const float halfWidth = static_cast<float>(areaWidth(ctx)) / (2.0f * scale);
    const float halfHeight = static_cast<float>(areaHeight(ctx)) / (2.0f * scale);
    const auto width = static_cast<float>(ctx.image->width);
    const auto height = static_cast<float>(ctx.image->height);
    ctx.centerX = width <= 2.0f * halfWidth ? width / 2.0f : ::std::clamp(ctx.centerX, halfWidth, width - halfWidth);
    ctx.centerY = height <= 2.0f * halfHeight ? height / 2.0f : ::std::clamp(ctx.centerY, halfHeight, height - halfHeight);
}

void updateMinimap(Context& ctx, float scale) {
    if (ctx.minimap == nullptr) return;
    const auto width = static_cast<float>(ctx.image->width);
    const auto height = static_cast<float>(ctx.image->height);
    const bool zoomedIn = width * scale > static_cast<float>(areaWidth(ctx)) + 1.0f || height * scale > static_cast<float>(areaHeight(ctx)) + 1.0f;
    if (!zoomedIn) {
        lv_obj_set_hidden(ctx.minimap, true);
        return;
    }
    lv_obj_set_hidden(ctx.minimap, false);

    // The minimap shows the whole image in a box of at most a quarter of the area
    const float mapScale = ::std::min(static_cast<float>(areaWidth(ctx)) / 4.0f / width, static_cast<float>(areaHeight(ctx)) / 4.0f / height);
    const auto mapWidth = static_cast<int32_t>(width * mapScale);
    const auto mapHeight = static_cast<int32_t>(height * mapScale);
    lv_obj_set_size(ctx.minimap, mapWidth, mapHeight);
    lv_image_set_src(ctx.minimapImage, ctx.image->drawBuffer);
    lv_image_set_pivot(ctx.minimapImage, 0, 0);
    lv_image_set_scale(ctx.minimapImage, static_cast<uint32_t>(::std::lround(mapScale / ctx.image->resolution * 256.0f)));

    const float viewWidth = static_cast<float>(areaWidth(ctx)) / scale;
    const float viewHeight = static_cast<float>(areaHeight(ctx)) / scale;
    lv_obj_set_pos(ctx.minimapView, static_cast<int32_t>((ctx.centerX - viewWidth / 2.0f) * mapScale), static_cast<int32_t>((ctx.centerY - viewHeight / 2.0f) * mapScale));
    lv_obj_set_size(ctx.minimapView, ::std::min(mapWidth, static_cast<int32_t>(viewWidth * mapScale)), ::std::min(mapHeight, static_cast<int32_t>(viewHeight * mapScale)));
}

/** Positions and scales the image for the zoom and centre in the context */
void applyTransform(Context& ctx) {
    if (ctx.imageWidget == nullptr || ctx.image == nullptr) return;
    const float scale = displayScale(ctx);
    clampCenter(ctx, scale);
    lv_image_set_scale(ctx.imageWidget, static_cast<uint32_t>(::std::max(1L, ::std::lround(scale / ctx.image->resolution * 256.0f))));
    const auto x = static_cast<int32_t>(::std::lround(static_cast<float>(areaWidth(ctx)) / 2.0f - ctx.centerX * scale));
    const auto y = static_cast<int32_t>(::std::lround(static_cast<float>(areaHeight(ctx)) / 2.0f - ctx.centerY * scale));
    lv_obj_set_pos(ctx.imageWidget, x, y);

    if (ctx.zoom <= 1.0f) {
        lv_label_set_text(ctx.zoomLabel, tr("Fit"));
    } else {
        lv_label_set_text_fmt(ctx.zoomLabel, "%ld%%", ::std::lround(scale * 100.0f));
    }
    updateMinimap(ctx, scale);
}

/** Zooms with the image point under (screenX, screenY) of the area staying in place */
void setZoom(Context& ctx, float zoom, float screenX, float screenY) {
    if (ctx.image == nullptr) return;
    const float oldScale = displayScale(ctx);
    const float imageX = ctx.centerX + (screenX - static_cast<float>(areaWidth(ctx)) / 2.0f) / oldScale;
    const float imageY = ctx.centerY + (screenY - static_cast<float>(areaHeight(ctx)) / 2.0f) / oldScale;
    ctx.zoom = ::std::clamp(zoom, 1.0f, MAX_ZOOM);
    const float newScale = displayScale(ctx);
    ctx.centerX = imageX - (screenX - static_cast<float>(areaWidth(ctx)) / 2.0f) / newScale;
    ctx.centerY = imageY - (screenY - static_cast<float>(areaHeight(ctx)) / 2.0f) / newScale;
    applyTransform(ctx);
}

void zoomAroundCenter(Context& ctx, float zoom) {
    setZoom(ctx, zoom, static_cast<float>(areaWidth(ctx)) / 2.0f, static_cast<float>(areaHeight(ctx)) / 2.0f);
}

void requestSharpen(Context& ctx) {
    task_event_group_signal(ctx.eventGroup, ctx.sharpenBit);
}

void pan(Context& ctx, float dx, float dy) {
    if (ctx.image == nullptr) return;
    const float scale = displayScale(ctx);
    ctx.centerX -= dx / scale;
    ctx.centerY -= dy / scale;
    applyTransform(ctx);
}

// endregion

// region Bars and widgets

void setBarsVisible(Context& ctx, bool visible) {
    ctx.barsVisible = visible;
    if (ctx.topBar == nullptr) return;
    const bool browsing = ctx.files.size() > 1;
    lv_obj_set_hidden(ctx.topBar, !visible);
    lv_obj_set_hidden(ctx.zoomBar, !visible || ctx.loading || ctx.image == nullptr);
    lv_obj_set_hidden(ctx.previousButton, !visible || !browsing);
    lv_obj_set_hidden(ctx.nextButton, !visible || !browsing);
    if (visible && ctx.hasPointer && !ctx.detailsVisible) {
        lv_timer_reset(ctx.hideTimer);
        lv_timer_resume(ctx.hideTimer);
    } else {
        lv_timer_pause(ctx.hideTimer);
    }
}

/** Keeps the bars visible for a while longer after the user did something */
void keepBarsVisible(Context& ctx) {
    if (ctx.barsVisible && ctx.hideTimer != nullptr && ctx.hasPointer && !ctx.detailsVisible) {
        lv_timer_reset(ctx.hideTimer);
    }
}

const char* typeName(ImageType type) {
    switch (type) {
        case ImageType::Png: return "PNG";
        case ImageType::Jpeg: return "JPEG";
        case ImageType::Svg: return "SVG";
        default: return "?";
    }
}

::std::string formatFileSize(long size) {
    char text[32];
    if (size >= 1024L * 1024L) {
        snprintf(text, sizeof(text), "%.1f MB", static_cast<double>(size) / (1024.0 * 1024.0));
    } else if (size >= 1024L) {
        snprintf(text, sizeof(text), "%.1f KB", static_cast<double>(size) / 1024.0);
    } else {
        snprintf(text, sizeof(text), "%ld B", size);
    }
    return text;
}

void addDetailRow(lv_obj_t* list, const char* name, const ::std::string& value) {
    auto* row = lv_obj_create(list);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(row, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollable(row, false);

    auto* nameLabel = lv_label_create(row);
    lv_label_set_text(nameLabel, name);
    lv_obj_set_style_text_opa(nameLabel, LV_OPA_70, LV_STATE_DEFAULT);
    auto* valueLabel = lv_label_create(row);
    lv_label_set_text(valueLabel, value.c_str());
    lv_label_set_long_mode(valueLabel, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_width(valueLabel, LV_PCT(100));
}

void updateDetails(Context& ctx) {
    if (ctx.details == nullptr) return;
    lv_obj_set_hidden(ctx.details, !ctx.detailsVisible);
    // The focus group only holds the details while they are shown
    if (!ctx.detailsVisible) {
        lv_group_remove_obj(ctx.detailsList);
    } else if (lv_obj_get_group(ctx.detailsList) == nullptr) {
        if (auto* group = lv_group_get_default()) {
            lv_group_add_obj(group, ctx.detailsList);
        }
    }
    lv_obj_clean(ctx.detailsList);
    addDetailRow(ctx.detailsList, tr("Name"), ctx.files[static_cast<size_t>(ctx.index)]);
    addDetailRow(ctx.detailsList, tr("Folder"), ctx.folder);
    if (ctx.image == nullptr) return;
    addDetailRow(ctx.detailsList, tr("Type"), typeName(ctx.image->type));
    addDetailRow(ctx.detailsList, tr("Size"), i18n::format("{} × {}", { ::std::to_string(ctx.image->width), ::std::to_string(ctx.image->height) }));
    if (ctx.image->divisor > 1) {
        addDetailRow(ctx.detailsList, tr("Decoded at"), i18n::format("1/{} · {} × {}", { ::std::to_string(ctx.image->divisor), ::std::to_string(ctx.image->drawBuffer->header.w), ::std::to_string(ctx.image->drawBuffer->header.h) }));
    }
    addDetailRow(ctx.detailsList, tr("File size"), formatFileSize(ctx.image->fileSize));
}

const char* errorMessage(LoadError error) {
    switch (error) {
        case LoadError::NotFound: return tr("The file can't be found or read.");
        case LoadError::Progressive: return tr("It's a progressive JPEG, which this device can't decode. Save it as a baseline JPEG and copy it again.");
        case LoadError::UnsupportedType: return tr("This type of image isn't supported.");
        case LoadError::OutOfMemory: return tr("There isn't enough memory to show this image.");
        default: return tr("The file is damaged or isn't an image.");
    }
}

/** Shows the committed state: the image, the spinner or the error, and the labels */
void updateWidgets(Context& ctx) {
    if (ctx.area == nullptr) return;
    const auto& name = ctx.files[static_cast<size_t>(ctx.index)];
    lv_label_set_text(ctx.titleLabel, name.c_str());
    if (ctx.files.size() > 1) {
        lv_label_set_text(ctx.subtitleLabel, i18n::format(tr("{} of {}"), { ::std::to_string(ctx.index + 1), ::std::to_string(ctx.files.size()) }).c_str());
        lv_obj_set_hidden(ctx.subtitleLabel, false);
    } else {
        lv_obj_set_hidden(ctx.subtitleLabel, true);
    }

    lv_obj_set_hidden(ctx.spinner, !ctx.loading);
    const bool showError = !ctx.loading && ctx.error != LoadError::None;
    lv_obj_set_hidden(ctx.errorBox, !showError);
    if (showError) {
        lv_label_set_text(ctx.errorText, errorMessage(ctx.error));
    }

    const bool showImage = !ctx.loading && ctx.image != nullptr;
    lv_obj_set_hidden(ctx.imageWidget, !showImage);
    lv_obj_set_hidden(ctx.zoomBar, !showImage || !ctx.barsVisible);
    if (showImage) {
        lv_image_set_src(ctx.imageWidget, ctx.image->drawBuffer);
        lv_image_set_pivot(ctx.imageWidget, 0, 0);
        applyTransform(ctx);
    } else if (ctx.minimap != nullptr) {
        lv_obj_set_hidden(ctx.minimap, true);
    }
    updateDetails(ctx);
}

// endregion

// region Actions

void showImageAt(Context& ctx, int index) {
    const int count = static_cast<int>(ctx.files.size());
    if (count < 2) return;
    ctx.requestedIndex = (index + count) % count;
    task_event_group_signal(ctx.eventGroup, ctx.loadBit);
}

void showNext(Context& ctx) { showImageAt(ctx, ctx.requestedIndex + 1); }
void showPrevious(Context& ctx) { showImageAt(ctx, ctx.requestedIndex - 1); }

void zoomIn(Context& ctx) {
    zoomAroundCenter(ctx, ctx.zoom * BUTTON_ZOOM_STEP);
    requestSharpen(ctx);
}

void zoomOut(Context& ctx) {
    zoomAroundCenter(ctx, ctx.zoom / BUTTON_ZOOM_STEP);
}

void zoomToFit(Context& ctx) {
    zoomAroundCenter(ctx, 1.0f);
}

void toggleDetails(Context& ctx) {
    ctx.detailsVisible = !ctx.detailsVisible;
    updateDetails(ctx);
    setBarsVisible(ctx, true);
}

// endregion

// region Event callbacks

Context* contextOf(lv_event_t* event) {
    return static_cast<Context*>(lv_event_get_user_data(event));
}

void onClosePressed(lv_event_t* event) { app_event_emit_close(contextOf(event)->appInstanceId); }
void onInfoPressed(lv_event_t* event) { toggleDetails(*contextOf(event)); }
void onPreviousPressed(lv_event_t* event) { showPrevious(*contextOf(event)); keepBarsVisible(*contextOf(event)); }
void onNextPressed(lv_event_t* event) { showNext(*contextOf(event)); keepBarsVisible(*contextOf(event)); }
void onZoomInPressed(lv_event_t* event) { zoomIn(*contextOf(event)); keepBarsVisible(*contextOf(event)); }
void onZoomOutPressed(lv_event_t* event) { zoomOut(*contextOf(event)); keepBarsVisible(*contextOf(event)); }
void onFitPressed(lv_event_t* event) { zoomToFit(*contextOf(event)); keepBarsVisible(*contextOf(event)); }

void onHideTimer(lv_timer_t* timer) {
    auto* ctx = static_cast<Context*>(lv_timer_get_user_data(timer));
    lv_timer_pause(timer);
    if (!ctx->detailsVisible) {
        setBarsVisible(*ctx, false);
    }
}

void onTapTimer(lv_timer_t* timer) {
    auto* ctx = static_cast<Context*>(lv_timer_get_user_data(timer));
    lv_timer_pause(timer);
    if (ctx->detailsVisible) {
        toggleDetails(*ctx);
    } else {
        setBarsVisible(*ctx, !ctx->barsVisible);
    }
}

/** The fingers on the image, in area coordinates. Pointers that aren't touch slots count as one finger. */
uint8_t getTouches(Context& ctx, lv_indev_t* indev, LvglPointerTouch* touches, uint8_t maxCount) {
    uint8_t count = lvgl_pointer_get_touches(indev, touches, maxCount);
    if (count == 0 && lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
        lv_indev_get_point(indev, &touches[0].point);
        count = 1;
    }
    lv_area_t coords;
    lv_obj_get_content_coords(ctx.area, &coords);
    for (uint8_t i = 0; i < count; i++) {
        touches[i].point.x -= coords.x1;
        touches[i].point.y -= coords.y1;
    }
    return count;
}

float distance(const lv_point_t& a, const lv_point_t& b) {
    return ::std::hypot(static_cast<float>(a.x - b.x), static_cast<float>(a.y - b.y));
}

void onPinch(Context& ctx, const LvglPointerTouch* touches) {
    const float midX = static_cast<float>(touches[0].point.x + touches[1].point.x) / 2.0f;
    const float midY = static_cast<float>(touches[0].point.y + touches[1].point.y) / 2.0f;
    const float fingers = ::std::max(1.0f, distance(touches[0].point, touches[1].point));
    if (!ctx.pinching) {
        // The image point between the fingers stays between them while they move
        const float scale = displayScale(ctx);
        ctx.pinching = true;
        ctx.gesturePinched = true;
        ctx.pinchStartDistance = fingers;
        ctx.pinchStartZoom = ctx.zoom;
        ctx.pinchImageX = ctx.centerX + (midX - static_cast<float>(areaWidth(ctx)) / 2.0f) / scale;
        ctx.pinchImageY = ctx.centerY + (midY - static_cast<float>(areaHeight(ctx)) / 2.0f) / scale;
        if (ctx.barsVisible) {
            setBarsVisible(ctx, false);
        }
        return;
    }
    ctx.zoom = ::std::clamp(ctx.pinchStartZoom * fingers / ctx.pinchStartDistance, 1.0f, MAX_ZOOM);
    const float scale = displayScale(ctx);
    ctx.centerX = ctx.pinchImageX - (midX - static_cast<float>(areaWidth(ctx)) / 2.0f) / scale;
    ctx.centerY = ctx.pinchImageY - (midY - static_cast<float>(areaHeight(ctx)) / 2.0f) / scale;
    applyTransform(ctx);
}

void onTap(Context& ctx, const lv_point_t& point) {
    const uint32_t now = lv_tick_get();
    const bool doubleTap = lv_tick_diff(now, ctx.lastTapTick) < DOUBLE_TAP_MS &&
        ::std::abs(point.x - ctx.lastTapPoint.x) < TAP_SLOP * 3 && ::std::abs(point.y - ctx.lastTapPoint.y) < TAP_SLOP * 3;
    if (doubleTap && ctx.image != nullptr) {
        lv_timer_pause(ctx.tapTimer);
        ctx.lastTapTick = 0;
        if (ctx.zoom > 1.0f) {
            zoomToFit(ctx);
        } else {
            setZoom(ctx, DOUBLE_TAP_ZOOM, static_cast<float>(point.x), static_cast<float>(point.y));
            requestSharpen(ctx);
        }
        return;
    }
    ctx.lastTapTick = now;
    ctx.lastTapPoint = point;
    // A single tap waits to see whether a second one follows
    lv_timer_reset(ctx.tapTimer);
    lv_timer_resume(ctx.tapTimer);
}

void onAreaEvent(lv_event_t* event) {
    auto& ctx = *contextOf(event);
    lv_indev_t* indev = lv_event_get_indev(event);
    if (indev == nullptr || lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) return;

    LvglPointerTouch touches[LVGL_POINTER_MAX_SLOTS];
    const uint8_t count = getTouches(ctx, indev, touches, LVGL_POINTER_MAX_SLOTS);
    switch (lv_event_get_code(event)) {
        case LV_EVENT_PRESSED:
            if (count <= 1) {
                ctx.pinching = false;
                ctx.gesturePinched = false;
                ctx.gestureMoved = false;
                ctx.dragX = 0;
                ctx.dragY = 0;
            }
            break;
        case LV_EVENT_PRESSING: {
            if (count >= 2 && ctx.multiTouch && ctx.image != nullptr) {
                onPinch(ctx, touches);
                break;
            }
            ctx.pinching = false;
            if (ctx.gesturePinched) break;
            lv_point_t vector;
            lv_indev_get_vect(indev, &vector);
            ctx.dragX += vector.x;
            ctx.dragY += vector.y;
            if (::std::abs(ctx.dragX) > TAP_SLOP || ::std::abs(ctx.dragY) > TAP_SLOP) {
                ctx.gestureMoved = true;
            }
            if (ctx.zoom > 1.0f) {
                pan(ctx, static_cast<float>(vector.x), static_cast<float>(vector.y));
            }
            break;
        }
        case LV_EVENT_RELEASED: {
            if (ctx.gesturePinched) {
                if (count <= 1) {
                    ctx.pinching = false;
                    requestSharpen(ctx);
                }
                break;
            }
            if (!ctx.gestureMoved) {
                lv_point_t point;
                lv_indev_get_point(indev, &point);
                lv_area_t coords;
                lv_obj_get_content_coords(ctx.area, &coords);
                point.x -= coords.x1;
                point.y -= coords.y1;
                onTap(ctx, point);
            } else if (ctx.zoom <= 1.0f && ::std::abs(ctx.dragX) > areaWidth(ctx) / 5 && ::std::abs(ctx.dragX) > ::std::abs(ctx.dragY)) {
                if (ctx.dragX < 0) {
                    showNext(ctx);
                } else {
                    showPrevious(ctx);
                }
            }
            break;
        }
        default:
            break;
    }
}

void onAreaKey(lv_event_t* event) {
    auto& ctx = *contextOf(event);
    const uint32_t key = lv_event_get_key(event);
    const float step = static_cast<float>(::std::min(areaWidth(ctx), areaHeight(ctx))) / 5.0f;
    const bool zoomed = ctx.zoom > 1.0f;
    switch (key) {
        case '+':
        case '=':
            zoomIn(ctx);
            break;
        case '-':
        case '_':
            zoomOut(ctx);
            break;
        case ' ':
            zoomToFit(ctx);
            break;
        case ',':
        case '<':
            showPrevious(ctx);
            break;
        case '.':
        case '>':
            showNext(ctx);
            break;
        case 'i':
            toggleDetails(ctx);
            break;
        case LV_KEY_ESC:
            app_event_emit_close(ctx.appInstanceId);
            break;
        case LV_KEY_LEFT:
            if (zoomed) pan(ctx, step, 0.0f); else showPrevious(ctx);
            break;
        case LV_KEY_RIGHT:
            if (zoomed) pan(ctx, -step, 0.0f); else showNext(ctx);
            break;
        case LV_KEY_UP:
            if (zoomed) pan(ctx, 0.0f, step); else lv_group_focus_prev(lv_obj_get_group(ctx.area));
            break;
        case LV_KEY_DOWN:
            if (zoomed) pan(ctx, 0.0f, -step); else lv_group_focus_next(lv_obj_get_group(ctx.area));
            break;
        default:
            return;
    }
    lv_event_stop_processing(event);
}

/** Enter on a keyboard or a trackball press shows or hides the bars */
void onAreaClicked(lv_event_t* event) {
    auto& ctx = *contextOf(event);
    lv_indev_t* indev = lv_event_get_indev(event);
    if (indev != nullptr && lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
        setBarsVisible(ctx, !ctx.barsVisible);
    }
}

void onAreaSizeChanged(lv_event_t* event) {
    applyTransform(*contextOf(event));
}

// endregion

// region Widgets

lv_obj_t* createOverlay(lv_obj_t* parent) {
    auto* overlay = lv_obj_create(parent);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(overlay, OVERLAY_OPA, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(overlay, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(overlay, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(overlay, lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_set_scrollable(overlay, false);
    return overlay;
}

/** A container for buttons that the arrow keys move between */
lv_obj_t* createButtonGroup(lv_obj_t* parent) {
    auto* group = lv_obj_create(parent);
    lv_obj_set_size(group, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(group, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(group, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(group, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(group, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(group, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(group, false);
    return group;
}

lv_obj_t* createIconButton(lv_obj_t* parent, const char* icon, bool sharedIcon, lv_event_cb_t callback, Context* ctx) {
    auto* button = lvgl_icon_button_create(parent);
    auto* iconLabel = lv_label_create(button);
    lv_label_set_text(iconLabel, icon);
    if (sharedIcon) {
        lv_obj_set_style_text_font(iconLabel, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    }
    lv_obj_set_style_text_color(iconLabel, lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_center(iconLabel);
    lv_obj_add_event_cb(button, callback, LV_EVENT_SHORT_CLICKED, ctx);
    return button;
}

void createTopBar(lv_obj_t* parent, Context& ctx) {
    ctx.topBar = createOverlay(parent);
    lv_obj_set_size(ctx.topBar, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_align(ctx.topBar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_pad_all(ctx.topBar, LV_DPX(4), LV_STATE_DEFAULT);
    lv_obj_set_style_pad_column(ctx.topBar, LV_DPX(4), LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(ctx.topBar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctx.topBar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    auto* closeGroup = createButtonGroup(ctx.topBar);
    auto* closeButton = createIconButton(closeGroup, LV_SYMBOL_CLOSE, false, onClosePressed, &ctx);
    lvgl_grid_navigation_add(closeGroup);

    auto* titles = lv_obj_create(ctx.topBar);
    lv_obj_set_height(titles, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(titles, 1);
    lv_obj_set_style_bg_opa(titles, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(titles, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(titles, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(titles, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollable(titles, false);
    ctx.titleLabel = lv_label_create(titles);
    lv_obj_set_width(ctx.titleLabel, LV_PCT(100));
    lv_label_set_long_mode(ctx.titleLabel, LV_LABEL_LONG_MODE_DOTS);
    ctx.subtitleLabel = lv_label_create(titles);
    lv_obj_set_style_text_opa(ctx.subtitleLabel, LV_OPA_70, LV_STATE_DEFAULT);
    lv_obj_set_style_text_font(ctx.subtitleLabel, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);

    auto* infoGroup = createButtonGroup(ctx.topBar);
    createIconButton(infoGroup, LVGL_ICON_SHARED_INFO, true, onInfoPressed, &ctx);
    lvgl_grid_navigation_add(infoGroup);
    window_manager_set_header(ctx.topBar, closeButton);
}

void createZoomBar(lv_obj_t* parent, Context& ctx) {
    ctx.zoomBar = createOverlay(parent);
    lv_obj_set_size(ctx.zoomBar, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(ctx.zoomBar, LV_ALIGN_BOTTOM_MID, 0, -LV_DPX(8));
    lv_obj_set_style_radius(ctx.zoomBar, LV_RADIUS_CIRCLE, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ctx.zoomBar, LV_DPX(2), LV_STATE_DEFAULT);
    lv_obj_set_style_pad_column(ctx.zoomBar, LV_DPX(2), LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(ctx.zoomBar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctx.zoomBar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    createIconButton(ctx.zoomBar, LV_SYMBOL_MINUS, false, onZoomOutPressed, &ctx);
    // The zoom level is also the button that fits the image to the screen
    auto* fitButton = lvgl_icon_button_create(ctx.zoomBar);
    lv_obj_set_width(fitButton, LV_DPX(56));
    ctx.zoomLabel = lv_label_create(fitButton);
    lv_obj_set_style_text_color(ctx.zoomLabel, lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_center(ctx.zoomLabel);
    lv_obj_add_event_cb(fitButton, onFitPressed, LV_EVENT_SHORT_CLICKED, &ctx);
    createIconButton(ctx.zoomBar, LV_SYMBOL_PLUS, false, onZoomInPressed, &ctx);
    lvgl_grid_navigation_add(ctx.zoomBar);
}

lv_obj_t* createSideButton(lv_obj_t* parent, Context& ctx, const char* icon, lv_align_t align, lv_event_cb_t callback) {
    auto* overlay = createOverlay(parent);
    lv_obj_set_size(overlay, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(overlay, LV_RADIUS_CIRCLE, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(overlay, 0, LV_STATE_DEFAULT);
    lv_obj_align(overlay, align, align == LV_ALIGN_LEFT_MID ? LV_DPX(6) : -LV_DPX(6), 0);
    auto* button = createIconButton(overlay, icon, false, callback, &ctx);
    // Keys go to the previous and next image with comma and period, not through the focus
    lv_group_remove_obj(button);
    return overlay;
}

void createErrorBox(lv_obj_t* parent, Context& ctx) {
    ctx.errorBox = lv_obj_create(parent);
    lv_obj_set_size(ctx.errorBox, LV_PCT(80), LV_SIZE_CONTENT);
    lv_obj_center(ctx.errorBox);
    lv_obj_set_style_bg_opa(ctx.errorBox, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx.errorBox, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ctx.errorBox, lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_set_style_text_align(ctx.errorBox, LV_TEXT_ALIGN_CENTER, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(ctx.errorBox, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ctx.errorBox, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(ctx.errorBox, false);
    lv_obj_set_clickable(ctx.errorBox, false);

    auto* icon = lv_label_create(ctx.errorBox);
    lv_label_set_text(icon, LV_SYMBOL_WARNING);
    ctx.errorTitle = lv_label_create(ctx.errorBox);
    lv_label_set_text(ctx.errorTitle, tr("Can't show this image"));
    ctx.errorText = lv_label_create(ctx.errorBox);
    lv_obj_set_width(ctx.errorText, LV_PCT(100));
    lv_label_set_long_mode(ctx.errorText, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_opa(ctx.errorText, LV_OPA_80, LV_STATE_DEFAULT);
}

void createDetails(lv_obj_t* parent, Context& ctx) {
    ctx.details = lv_obj_create(parent);
    lv_obj_set_size(ctx.details, LV_PCT(40), LV_PCT(100));
    lv_obj_set_style_min_width(ctx.details, ::std::min<int32_t>(LV_DPX(200), lv_obj_get_content_width(parent)), LV_STATE_DEFAULT);
    lv_obj_set_style_max_width(ctx.details, LV_PCT(100), LV_STATE_DEFAULT);
    lv_obj_align(ctx.details, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_radius(ctx.details, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(ctx.details, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_hidden(ctx.details, true);

    // Below the top bar, so the details button stays reachable
    auto* spacer = lv_obj_create(ctx.details);
    lv_obj_set_size(spacer, 1, lv_obj_get_height(ctx.topBar));
    lv_obj_set_style_bg_opa(spacer, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(spacer, 0, LV_STATE_DEFAULT);

    auto* heading = lv_label_create(ctx.details);
    lv_label_set_text(heading, tr("Details"));
    lv_obj_set_style_text_font(heading, lvgl_get_text_font(FONT_SIZE_LARGE), LV_STATE_DEFAULT);

    ctx.detailsList = lv_obj_create(ctx.details);
    lv_obj_set_size(ctx.detailsList, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(ctx.detailsList, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx.detailsList, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(ctx.detailsList, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(ctx.detailsList, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollable(ctx.detailsList, false);
    // The rows are focusable, so the keys can scroll to them on small displays
    lvgl_grid_navigation_add(ctx.detailsList);
    lv_group_remove_obj(ctx.detailsList);
}

void createMinimap(lv_obj_t* parent, Context& ctx) {
    ctx.minimap = lv_obj_create(parent);
    lv_obj_align(ctx.minimap, LV_ALIGN_BOTTOM_RIGHT, -LV_DPX(8), -LV_DPX(8));
    lv_obj_set_style_pad_all(ctx.minimap, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ctx.minimap, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(ctx.minimap, lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx.minimap, 1, LV_STATE_DEFAULT);
    lv_obj_set_style_border_post(ctx.minimap, true, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ctx.minimap, lv_color_black(), LV_STATE_DEFAULT);
    lv_obj_set_scrollable(ctx.minimap, false);
    lv_obj_set_clickable(ctx.minimap, false);
    lv_obj_set_hidden(ctx.minimap, true);

    ctx.minimapImage = lv_image_create(ctx.minimap);
    lv_obj_set_style_image_opa(ctx.minimapImage, LV_OPA_70, LV_STATE_DEFAULT);
    ctx.minimapView = lv_obj_create(ctx.minimap);
    lv_obj_set_style_bg_opa(ctx.minimapView, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(ctx.minimapView, lv_theme_get_color_primary(ctx.minimap), LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx.minimapView, 2, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ctx.minimapView, 0, LV_STATE_DEFAULT);
    lv_obj_set_clickable(ctx.minimapView, false);
}

void onWindowDeleted(lv_event_t* event) {
    auto& ctx = *contextOf(event);
    if (ctx.tapTimer != nullptr) lv_timer_delete(ctx.tapTimer);
    if (ctx.hideTimer != nullptr) lv_timer_delete(ctx.hideTimer);
    ctx.tapTimer = nullptr;
    ctx.hideTimer = nullptr;
    ctx.area = nullptr;
    ctx.imageWidget = nullptr;
    ctx.spinner = nullptr;
    ctx.errorBox = nullptr;
    ctx.errorTitle = nullptr;
    ctx.errorText = nullptr;
    ctx.topBar = nullptr;
    ctx.titleLabel = nullptr;
    ctx.subtitleLabel = nullptr;
    ctx.zoomBar = nullptr;
    ctx.zoomLabel = nullptr;
    ctx.previousButton = nullptr;
    ctx.nextButton = nullptr;
    ctx.details = nullptr;
    ctx.detailsList = nullptr;
    ctx.minimap = nullptr;
    ctx.minimapImage = nullptr;
    ctx.minimapView = nullptr;
    ctx.pinching = false;
}

void createWidgets(lv_obj_t* parent, Context& ctx) {
    lv_obj_add_event_cb(parent, onWindowDeleted, LV_EVENT_DELETE, &ctx);

    auto* root = lv_obj_create(parent);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_all(root, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(root, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(root, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(root, lv_color_black(), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(root, false);

    // The top bar goes first, so it comes first in the focus order
    createTopBar(root, ctx);

    ctx.area = lv_obj_create(root);
    lv_obj_move_to_index(ctx.area, 0);
    lv_obj_set_size(ctx.area, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_all(ctx.area, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx.area, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(ctx.area, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ctx.area, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(ctx.area, false);
    lv_obj_set_scroll_chain(ctx.area, false);
    lv_obj_set_gesture_bubble(ctx.area, false);
    lv_obj_add_event_cb(ctx.area, onAreaEvent, LV_EVENT_PRESSED, &ctx);
    lv_obj_add_event_cb(ctx.area, onAreaEvent, LV_EVENT_PRESSING, &ctx);
    lv_obj_add_event_cb(ctx.area, onAreaEvent, LV_EVENT_RELEASED, &ctx);
    lv_obj_add_event_cb(ctx.area, onAreaKey, LV_EVENT_KEY, &ctx);
    lv_obj_add_event_cb(ctx.area, onAreaClicked, LV_EVENT_CLICKED, &ctx);
    lv_obj_add_event_cb(ctx.area, onAreaSizeChanged, LV_EVENT_SIZE_CHANGED, &ctx);
    if (auto* group = lv_group_get_default()) {
        lv_group_add_obj(group, ctx.area);
    }

    ctx.imageWidget = lv_image_create(ctx.area);
    lv_obj_set_clickable(ctx.imageWidget, false);
    lv_image_set_antialias(ctx.imageWidget, true);

    ctx.spinner = lvgl_spinner_create(ctx.area);
    lv_obj_center(ctx.spinner);
    createErrorBox(ctx.area, ctx);

    createMinimap(root, ctx);
    ctx.previousButton = createSideButton(root, ctx, LV_SYMBOL_LEFT, LV_ALIGN_LEFT_MID, onPreviousPressed);
    ctx.nextButton = createSideButton(root, ctx, LV_SYMBOL_RIGHT, LV_ALIGN_RIGHT_MID, onNextPressed);
    createZoomBar(root, ctx);
    lv_obj_move_foreground(ctx.topBar);
    lv_obj_update_layout(root);
    createDetails(root, ctx);
    lv_obj_move_foreground(ctx.topBar);

    ctx.tapTimer = lv_timer_create(onTapTimer, DOUBLE_TAP_MS, &ctx);
    lv_timer_pause(ctx.tapTimer);
    ctx.hideTimer = lv_timer_create(onHideTimer, HIDE_BARS_MS, &ctx);
    lv_timer_pause(ctx.hideTimer);

    // Without a touchscreen the image has the focus instead of the close button, so the keys zoom and browse right away
    if (!ctx.hasPointer) {
        lv_group_focus_obj(ctx.area);
    }

    updateWidgets(ctx);
    setBarsVisible(ctx, ctx.barsVisible);
}

// endregion

// region App task

/** Replaces the shown image. Call with the LVGL lock held. Returns the old image, to be freed without the lock. */
Image* replaceImage(Context& ctx, Image* image) {
    Image* old = ctx.image;
    if (old != nullptr) {
        if (ctx.imageWidget != nullptr) lv_image_set_src(ctx.imageWidget, nullptr);
        if (ctx.minimapImage != nullptr) lv_image_set_src(ctx.minimapImage, nullptr);
        lv_image_cache_drop(old->drawBuffer);
    }
    ctx.image = image;
    return old;
}

void loadRequestedImage(Context& ctx) {
    lvgl_lock();
    const int index = ctx.requestedIndex;
    ctx.loading = true;
    ctx.detailsVisible = false;
    // Closing the details resumes the timer that hides the bars
    setBarsVisible(ctx, ctx.barsVisible);
    // The previous image is released first, so its memory can be used for this one
    Image* old = replaceImage(ctx, nullptr);
    ctx.index = index;
    updateWidgets(ctx);
    lvgl_unlock();
    freeImage(old);

    const auto path = currentPath(ctx, index);
    LOG_I(TAG, "Opening %s", path.c_str());
    Image* image = nullptr;
    const LoadError error = loadImage(path, ctx.maxWidth, ctx.maxHeight, 1.0f, &image);
    if (error != LoadError::None) {
        LOG_W(TAG, "Failed to open %s (%d)", path.c_str(), static_cast<int>(error));
    }

    lvgl_lock();
    if (ctx.requestedIndex != index) {
        // Another image was asked for meanwhile
        lvgl_unlock();
        freeImage(image);
        task_event_group_signal(ctx.eventGroup, ctx.loadBit);
        return;
    }
    replaceImage(ctx, image);
    ctx.error = error;
    ctx.loading = false;
    ctx.zoom = 1.0f;
    if (image != nullptr) {
        ctx.centerX = static_cast<float>(image->width) / 2.0f;
        ctx.centerY = static_cast<float>(image->height) / 2.0f;
    }
    updateWidgets(ctx);
    lvgl_unlock();
}

/** Decodes the shown image again with more pixels, when the zoom asks for them */
void sharpenImage(Context& ctx) {
    lvgl_lock();
    const int index = ctx.index;
    const float zoom = ctx.zoom;
    const Image* current = ctx.image;
    const bool sharper = !ctx.loading && current != nullptr && canLoadSharper(*current, ctx.maxWidth, ctx.maxHeight, zoom);
    lvgl_unlock();
    if (!sharper) return;

    Image* image = nullptr;
    if (loadImage(currentPath(ctx, index), ctx.maxWidth, ctx.maxHeight, zoom, &image) != LoadError::None) {
        return;
    }

    lvgl_lock();
    Image* old = nullptr;
    // A lack of memory can give a lower resolution than the shown one
    if (ctx.image == current && ctx.index == index && !ctx.loading && image->resolution > current->resolution) {
        // The centre is in image pixels, so it stays the same with the new resolution
        old = replaceImage(ctx, image);
        image = nullptr;
        updateWidgets(ctx);
    }
    lvgl_unlock();
    freeImage(old);
    freeImage(image);
}

bool hasMultiTouch() {
    lv_indev_t* indev = lv_indev_get_next(nullptr);
    while (indev != nullptr) {
        if (lvgl_pointer_get_slot_index(indev) >= 1) {
            return true;
        }
        indev = lv_indev_get_next(indev);
    }
    return false;
}

int32_t appMain(int argc, char* argv[]) {
    const AppInstanceId appInstanceId = app_scheduler_current_app_id();
    if (argc < 1) {
        LOG_E(TAG, "No file to open");
        return 1;
    }

    auto* ctx = newObject<Context>();
    check(ctx != nullptr);
    ctx->appInstanceId = appInstanceId;
    listFolder(*ctx, argv[0]);

    lvgl_lock();
    auto* display = lv_display_get_default();
    ctx->maxWidth = static_cast<int>(lv_display_get_horizontal_resolution(display));
    ctx->maxHeight = static_cast<int>(lv_display_get_vertical_resolution(display));
    ctx->hasPointer = lvgl_indev_exists(LV_INDEV_TYPE_POINTER);
    ctx->multiTouch = hasMultiTouch();
    lvgl_unlock();

    TaskEventGroup eventGroup {};
    task_event_group_construct(&eventGroup);
    ctx->eventGroup = &eventGroup;
    check(task_event_group_claim_bit(&eventGroup, &ctx->loadBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&eventGroup, &ctx->sharpenBit) == ERROR_NONE);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &eventGroup) == ERROR_NONE);

    WindowId window = 0;
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(appInstanceId, &eventGroup, &window, nullptr) != ERROR_NONE;
    task_event_group_signal(&eventGroup, ctx->loadBit);

    while (!shouldClose) {
        uint32_t flags = 0;
        task_event_group_wait_any(&eventGroup, &flags, portMAX_DELAY);

        // Before the image is decoded, which takes a while
        WindowContent content {};
        if (window_manager_begin(window, &content)) {
            if (content.is_new) {
                createWidgets(content.root, *ctx);
            }
            window_manager_end(window);
        }

        if ((flags & ctx->loadBit) != 0) {
            loadRequestedImage(*ctx);
        } else if ((flags & ctx->sharpenBit) != 0) {
            sharpenImage(*ctx);
        }

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
                break;
            }
        }
    }

    window_manager_close(window);
    lvgl_lock();
    Image* image = replaceImage(*ctx, nullptr);
    lvgl_unlock();
    freeImage(image);

    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_release_bit(&eventGroup, ctx->sharpenBit);
    task_event_group_release_bit(&eventGroup, ctx->loadBit);
    task_event_group_destruct(&eventGroup);
    deleteObject(ctx);
    return 0;
}

// endregion

} // namespace

void start(const ::std::string& file) {
    const char* argv[] = { file.c_str() };
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_context_set_arguments_ext(&context, 1, argv);
    app_start_with_context(&context, &instanceId);
}

extern const ::AppManifest manifest = {
    .id = "tactility.imageviewer",
    .name = "Image Viewer",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = {}
};

} // namespace tt::app::imageviewer
