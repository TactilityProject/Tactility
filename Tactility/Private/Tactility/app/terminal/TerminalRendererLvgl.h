#pragma once

#include <Tactility/app/terminal/TerminalRenderer.h>

#include <lvgl.h>

#include <atomic>

/**
 * Draws the terminal into an LVGL canvas, so it can live in a regular window while LVGL keeps
 * running. The frame is kept in a canvas-sized buffer that survives the canvas itself being deleted
 * and recreated by the window manager.
 */
class TerminalRendererLvgl : public TerminalRenderer {
public:
    ~TerminalRendererLvgl() override;

    /** Sizes the grid to the canvas given to attachCanvas(), which must happen first, and the space below it in its parent. */
    bool begin(Device* display) override;

    /** Releases all resources and deletes the attached canvas, since it would still show the freed buffer. */
    void end() override;

    bool updateSize(bool& resized) override;

    bool isShown() const override { return canvas_ != nullptr; }

    /**
     * Shows the frame on the given canvas, or detaches from it when nullptr.
     * @warning Caller must hold the LVGL lock.
     */
    void attachCanvas(lv_obj_t* canvas);

    int takeScrollPixels() override { return pendingPixels_.exchange(0); }

    void setScrollPixelOffset(int pixels) override;

    /** Asks to scroll the history by a page: back into it when backwards, towards the present otherwise */
    void requestPageScroll(bool backwards) {
        const int lines = rows() > 1 ? rows() - 1 : 1;
        pendingPixels_ += (backwards ? lines : -lines) * cellHeight;
    }

protected:
    void beginFrame() override;
    void endFrame() override;
    void present(int yStart, int yEnd) override;

private:
    /** The size of the frame for the attached canvas. Call with the LVGL lock held. */
    void getFrameSize(lv_obj_t* canvas, int& width, int& height) const;

    /** Allocates the buffers for a frame of this size, and shows the frame on the canvas */
    bool allocate(Device* displayDevice, int width, int height);

    void freeBuffers();

    static void onCanvasEvent(lv_event_t* event);

    /** Moves the frame up when the canvas is shorter than the frame and the cursor is below its bottom */
    int getShift(lv_obj_t* canvas) const;

    /** Shows the canvas buffer, which starts with the row above the grid, moved down by the scroll pixel offset */
    void applyCanvasOffset(lv_obj_t* canvas);

    // Pixels to scroll, added by touch drags on the LVGL thread and taken by the terminal's I/O task
    std::atomic<int> pendingPixels_ = 0;
    // Set by the I/O task and shown when the next frame ends, together with the rows it draws
    std::atomic<int> requestedPixelOffset_ = 0;
    // The offset that is shown. Owned by the LVGL lock.
    int pixelOffset_ = 0;
    // How far the frame is moved up, so the cursor stays visible above e.g. an on-screen keyboard. Owned by the LVGL lock.
    int shift_ = 0;
    // Fingers down and their mean y at the previous drag event
    uint8_t dragFingers_ = 0;
    int32_t dragY_ = 0;

    // Owned by the LVGL lock, but read without it by isShown().
    std::atomic<lv_obj_t*> canvas_ = nullptr;

    // The whole frame, as shown by the canvas.
    PixelBuffer* canvasBuffer_ = nullptr;
};
