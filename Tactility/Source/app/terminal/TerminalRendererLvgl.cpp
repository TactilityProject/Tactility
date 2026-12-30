#include <Tactility/app/terminal/TerminalRendererLvgl.h>

#include <graphics/pixel_buffer.h>

#include <lvgl/devices/pointer.h>
#include <lvgl/lvgl.h>

#include <tactility/log.h>

#include <algorithm>

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

constexpr auto* TAG = "TermRenderLvgl";

TerminalRendererLvgl::~TerminalRendererLvgl() {
    end();
}

bool TerminalRendererLvgl::begin(Device* displayDevice) {
    lvgl_lock();
    lv_obj_t* canvas = canvas_;
    if (canvas == nullptr) {
        lvgl_unlock();
        LOG_E(TAG, "No canvas attached");
        return false;
    }
    int width = 0;
    int height = 0;
    getFrameSize(canvas, width, height);
    lvgl_unlock();
    return allocate(displayDevice, width, height);
}

void TerminalRendererLvgl::getFrameSize(lv_obj_t* canvas, int& width, int& height) const {
    lv_obj_update_layout(canvas);
    width = lv_obj_get_width(canvas);
    // The canvas gets the space of the on-screen keyboard below it when that is hidden, so the frame covers both
    lv_area_t canvasArea;
    lv_area_t parentArea;
    lv_obj_get_coords(canvas, &canvasArea);
    lv_obj_get_content_coords(lv_obj_get_parent(canvas), &parentArea);
    height = parentArea.y2 - canvasArea.y1 + 1;
}

bool TerminalRendererLvgl::updateSize(bool& resized) {
    resized = false;
    lvgl_lock();
    lv_obj_t* canvas = canvas_;
    int width = frameWidth;
    int height = frameHeight;
    if (canvas != nullptr) {
        getFrameSize(canvas, width, height);
    }
    lvgl_unlock();
    // A window can be too small for text for a moment, e.g. while the display rotates
    if ((width == frameWidth && height == frameHeight) || width < cellWidth || height < cellHeight) {
        return true;
    }
    Device* const displayDevice = display;
    freeBuffers();
    if (!allocate(displayDevice, width, height)) {
        return false;
    }
    resized = true;
    return true;
}

bool TerminalRendererLvgl::allocate(Device* displayDevice, int width, int height) {
    frameWidth = width;
    frameHeight = height;
    panelWidth = frameWidth;
    panelHeight = frameHeight;

    // LVGL converts to the display's own format when flushing.
    if (!allocateCommon(displayDevice, DISPLAY_COLOR_FORMAT_RGB565)) {
        return false;
    }

    // One row more than the frame: the row above the grid, shown while scrolling by part of a row.
    // The grid starts at the top, so the row above lies directly above it.
    renderRowAbove = true;
    originY = 0;
    canvasBuffer_ = pixel_buffer_create(DISPLAY_COLOR_FORMAT_RGB565, frameWidth, frameHeight + cellHeight);
    if (canvasBuffer_ == nullptr) {
        LOG_E(TAG, "Failed to allocate canvas buffer");
        freeCommon();
        return false;
    }

    clearPanelOnce();

    lvgl_lock();
    attachCanvas(canvas_);
    lvgl_unlock();

    LOG_I(TAG, "Terminal %dx%d cells (%dx%d px) on %dx%d canvas",
             cols, rowCount, cellWidth, cellHeight, frameWidth, frameHeight);
    return true;
}

void TerminalRendererLvgl::end() {
    if (canvasBuffer_ != nullptr) {
        lvgl_lock();
        lv_obj_t* canvas = canvas_;
        if (canvas != nullptr) {
            lv_obj_delete(canvas);
            canvas_ = nullptr;
        }
        lvgl_unlock();
    }
    freeBuffers();
}

void TerminalRendererLvgl::freeBuffers() {
    lvgl_lock();
    if (canvas_ != nullptr) {
        // It would still draw the freed buffer
        lv_image_set_src(canvas_, nullptr);
    }
    pixel_buffer_free(canvasBuffer_);
    canvasBuffer_ = nullptr;
    lvgl_unlock();
    freeCommon();
}

void TerminalRendererLvgl::attachCanvas(lv_obj_t* canvas) {
    // A canvas is detached when it's deleted, which also removes its event callbacks
    lv_obj_t* previous = canvas_;
    canvas_ = canvas;
    if (canvas != nullptr && previous != canvas) {
        lv_obj_add_event_cb(canvas, onCanvasEvent, LV_EVENT_PRESSED, this);
        lv_obj_add_event_cb(canvas, onCanvasEvent, LV_EVENT_PRESSING, this);
    }
    if (canvas != nullptr && canvasBuffer_ != nullptr) {
        lv_canvas_set_buffer(canvas, pixel_buffer_get_data(canvasBuffer_), frameWidth, frameHeight + cellHeight, LV_COLOR_FORMAT_RGB565);
        lv_image_set_inner_align(canvas, LV_IMAGE_ALIGN_TOP_LEFT);
        applyCanvasOffset(canvas);
    }
}

int TerminalRendererLvgl::getShift(lv_obj_t* canvas) const {
    const int hidden = frameHeight - lv_obj_get_height(canvas);
    if (hidden <= 0) {
        return 0;
    }
    int column = 0;
    int row = 0;
    int visible = 0;
    vterm_get_cursor(session, vterm_get_active(session), &column, &row, &visible);
    const int cursorBottom = originY + (row + 1) * cellHeight;
    return std::clamp(cursorBottom - (frameHeight - hidden), 0, hidden);
}

void TerminalRendererLvgl::applyCanvasOffset(lv_obj_t* canvas) {
    lv_image_set_offset_y(canvas, pixelOffset_ - cellHeight - shift_);
}

void TerminalRendererLvgl::setScrollPixelOffset(int pixels) {
    requestedPixelOffset_ = pixels;
}

// LVGL draws the frame only when all its rows are drawn, so a scroll never shows rows of different frames
void TerminalRendererLvgl::beginFrame() {
    lvgl_lock();
}

void TerminalRendererLvgl::endFrame() {
    lv_obj_t* canvas = canvas_;
    const int requested = requestedPixelOffset_;
    const int shift = canvas != nullptr ? getShift(canvas) : 0;
    if (requested != pixelOffset_ || shift != shift_) {
        pixelOffset_ = requested;
        shift_ = shift;
        if (canvas != nullptr && canvasBuffer_ != nullptr) {
            applyCanvasOffset(canvas);
        }
    }
    lvgl_unlock();
}

/** The mean y of the fingers on the touch device of indev, 0 fingers when none is down */
static uint8_t getFingers(lv_indev_t* indev, int32_t& y) {
    LvglPointerTouch touches[LVGL_POINTER_MAX_SLOTS];
    uint8_t count = lvgl_pointer_get_touches(indev, touches, LVGL_POINTER_MAX_SLOTS);
    // Pointers that aren't touch slots, such as a mouse, count as one finger
    if (count == 0 && lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
        lv_indev_get_point(indev, &touches[0].point);
        count = 1;
    }
    int32_t sum = 0;
    for (uint8_t i = 0; i < count; i++) {
        sum += touches[i].point.y;
    }
    y = count > 0 ? sum / count : 0;
    return count;
}

// Dragging down with one or more fingers scrolls back into history, as with any scrolled content.
// Every finger sends its own events, so the fingers are followed as one through their mean y.
void TerminalRendererLvgl::onCanvasEvent(lv_event_t* event) {
    auto* self = static_cast<TerminalRendererLvgl*>(lv_event_get_user_data(event));
    int32_t y = 0;
    const uint8_t fingers = getFingers(lv_event_get_indev(event), y);
    const bool gestureStarts = lv_event_get_code(event) == LV_EVENT_PRESSED && fingers <= 1;
    // A finger that comes or goes moves the mean, which isn't a drag
    if (gestureStarts || fingers != self->dragFingers_) {
        self->dragFingers_ = fingers;
        self->dragY_ = y;
        return;
    }
    self->pendingPixels_ += y - self->dragY_;
    self->dragY_ = y;
}

void TerminalRendererLvgl::present(int yStart, int yEnd) {
    // Locked during the blit too, as LVGL may be drawing the canvas from this buffer
    lvgl_lock();
    pixel_buffer_blit(canvasBuffer_, 0, yStart + cellHeight, frameBuffer, 0, 0, frameWidth, yEnd - yStart, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);

    lv_obj_t* canvas = canvas_;
    if (canvas != nullptr) {
        // The canvas buffer starts with the row above the grid, and is shown moved up by a row and the shift minus the scroll pixel offset
        lv_area_t area;
        lv_obj_get_coords(canvas, &area);
        const int32_t top = area.y1 + pixelOffset_ - shift_;
        area.y1 = top + yStart;
        area.y2 = top + yEnd - 1;
        lv_obj_invalidate_area(canvas, &area);
    }
    lvgl_unlock();
}
