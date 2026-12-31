#pragma once

#include <cstddef>
#include <cstdint>

#include <Tactility/settings/TerminalSettings.h>

#include <tactility/drivers/display.h>

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

struct BinFont;
struct Device;
struct PixelBuffer;
class Scrollback;

/**
 * Draws the active vterm's cell grid to a display device.
 *
 * Glyph painting, the shadow buffer, cursor blink, and per-row dirty-tracking live here. A
 * subclass supplies the panel/frame relationship and how a row reaches the display: see
 * TerminalRendererPpa (hardware rotate) and TerminalRendererGeneric (direct blit).
 *
 * Painted and presented one row at a time, so frameBuffer only ever holds a single row.
 * presentRegion()/finishFrame() accumulate rows and flip/push the whole buffer once per frame - a
 * per-row push would show a mix of stale and fresh rows, since a hw double buffer's zero-copy
 * path flips on any write regardless of the sub-rect given.
 *
 * Must be used only while LVGL is stopped, since it writes to the display directly. The exception
 * is TerminalRendererLvgl, which draws into an LVGL canvas instead.
 */
class TerminalRenderer {
public:
    virtual ~TerminalRenderer() = default;

    /**
     * Sets the monospace font to draw with. The cell size is the advance width of 'M' by the font's
     * line height. Must be called before begin(), and the font must outlive end().
     */
    void setFont(BinFont* font) { this->font = font; }

    /**
     * Sets what to draw. Must be called before begin(), and both must outlive end().
     * @param[in] scrollback the history that the view can be scrolled back into, or nullptr when there is none
     */
    void setSession(vterm_session_t* session, const Scrollback* scrollback) {
        this->session = session;
        this->scrollback = scrollback;
    }

    /** Takes effect at the next render() that draws the cursor */
    void setCursorStyle(tt::settings::terminal::CursorStyle style) { cursorStyle = style; }

    /** Without blinking, the cursor is always shown */
    void setCursorBlink(bool blink) {
        cursorBlink = blink;
        blinkOn = true;
    }

    /** Allocates buffers. Glyphs are drawn at native size, never scaled. */
    virtual bool begin(Device* display) = 0;

    /** Releases all resources. */
    virtual void end() = 0;

    /**
     * Repaints changed cells and presents the frame. Pass true to redraw everything.
     * Also drives the cursor blink, so must be called regularly even when nothing has changed.
     */
    void render(bool force = false);

    /** Terminal grid dimensions. */
    int columns() const { return cols; }
    int rows() const { return rowCount; }

    /** The most columns that the grid can get while the terminal runs */
    virtual int maxColumns() const { return cols; }

    /**
     * Follows a change of the size of the terminal on screen. Call it on the task that renders.
     * @param[out] resized whether the size changed, which requires drawing everything again. The grid can still have the same dimensions.
     * @retval false the buffers for the new size could not be allocated, so the terminal can't be shown anymore
     */
    virtual bool updateSize(bool& resized) {
        resized = false;
        return true;
    }

    /** Called by the I/O task before every pass, e.g. to make the widgets when the window is shown */
    virtual void prepare() {}

    /** False while the terminal is not on screen, e.g. when another app's window covers it. */
    virtual bool isShown() const { return true; }

    /** Whether the keys of keyboards go to the terminal */
    virtual bool hasFocus() const { return isShown(); }

    /**
     * Takes the distance in pixels that touch input asked to scroll since the last call.
     * @return positive to scroll back into history, negative towards the present
     */
    virtual int takeScrollPixels() { return 0; }

    /**
     * Moves the grid down by part of a row, showing part of the row above it. Only does something when the renderer
     * draws the row above the grid (renderRowAbove).
     * @param[in] pixels 0 up to the cell height
     */
    virtual void setScrollPixelOffset(int pixels) { (void)pixels; }

    int cellHeightPixels() const { return cellHeight; }

protected:
    /** Called when render() starts and ends, also when it draws nothing */
    virtual void beginFrame() {}
    virtual void endFrame() {}

    void paintCell(int row, int col, uint16_t ch, uint16_t attr);
    void paintCursor(int row, int col);

    /**
     * Turns frameBuffer's current row (pixels [yStart, yEnd)) into panel-oriented pixels and
     * hands them to presentRegion() - or writes directly into the hw double buffer and sets
     * hwBufferDirty itself, skipping presentRegion().
     */
    virtual void present(int yStart, int yEnd) = 0;

    /**
     * Common begin() work: computes the cell grid and allocates frameBuffer (one row) + shadow.
     * The subclass must set display/panelWidth/panelHeight/frameWidth/frameHeight first.
     */
    bool allocateCommon(Device* display);

    /** Like allocateCommon(Device*), but with frameBuffer in the given format instead of the display's. */
    bool allocateCommon(Device* display, enum DisplayColorFormat frameColorFormat);

    /** Frees frameBuffer, fullFrameBuffer, shadow, and the borrowed hw double buffer, if any. */
    void freeCommon();

    /**
     * Zeroes frameBuffer and presents it across the full panel height once, blanking the
     * letterbox margins. Call from begin(), after allocateCommon() and any subclass output buffer
     * are ready.
     */
    void clearPanelOnce();

    /**
     * Queries DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME and DISPLAY_COLOR_FORMAT_MONOCHROME
     * (monochrome always implies full-frame here, regardless of the driver's own flag). If either
     * applies and there's no hw double buffer, allocates a panel-sized buffer for
     * presentRegion()/finishFrame() to accumulate into, since such a display can't take a partial
     * display_draw_bitmap() rect. Call from begin(), after acquireHwDoubleBuffer() and any
     * subclass output buffer are ready.
     * @retval false allocation failed; the subclass's begin() should fail too
     */
    bool allocateFullFrameBufferIfNeeded();

    /**
     * Places src's full regionW x regionH extent at (regionX, regionY) via pixel_buffer_blit().
     * Accumulates into hwFrameBuffers or fullFrameBuffer (see finishFrame()) when either applies,
     * otherwise pushes directly via display_draw_bitmap() as a genuine partial update.
     */
    void presentRegion(struct PixelBuffer* src, int regionX, int regionY, int regionW, int regionH);

    /**
     * Seeds hwFrameBuffers[backBufferIndex] from the other buffer on the first write since the
     * last flip, since only rows touched this frame get repainted afterward. A subclass writing
     * directly into hwFrameBuffers (bypassing presentRegion()) must call this itself first.
     */
    void ensureBackBufferSeeded();

    /**
     * Call once after render()'s row loop. Pushes whichever buffer accumulated writes this
     * frame, whole, and flips backBufferIndex in the hw case.
     */
    void finishFrame();

    /** Wraps the display's two panel-sized frame buffers as hwFrameBuffers[0/1] (non-owning - see
     * pixel_buffer_wrap()) and sets usingHwFrameBuffer, if it reports any. */
    bool acquireHwDoubleBuffer();

    vterm_session_t* session = nullptr;
    const Scrollback* scrollback = nullptr;

    Device* display = nullptr;

    // True for a monochrome display. paintCell() then draws every non-black colour as white.
    bool monochrome = false;

    // Scratch buffer glyphs are painted into before being pushed. Sized for one text row, not the
    // whole frame.
    PixelBuffer* frameBuffer = nullptr;
    int frameWidth = 0;
    int frameHeight = 0;

    // Pixel y of the row currently being painted; paintCell() subtracts it to index into the
    // small, reused frameBuffer.
    int currentRowYOffset = 0;

    // Panel dimensions in its own native orientation.
    int panelWidth = 0;
    int panelHeight = 0;

    // The panel's own double buffers (acquireHwDoubleBuffer()), wrapped non-owning, or unset if a
    // subclass uses its own output buffer instead.
    PixelBuffer* hwFrameBuffers[2] = { nullptr, nullptr };
    int backBufferIndex = 1;
    bool usingHwFrameBuffer = false;
    // Set when hwFrameBuffers[backBufferIndex] has unflushed writes; finishFrame() flips only then.
    bool hwBufferDirty = false;

    // See allocateFullFrameBufferIfNeeded()/presentRegion()/finishFrame().
    bool fullFrameRequired = false;
    PixelBuffer* fullFrameBuffer = nullptr;
    bool fullFrameDirty = false;

    // Copy of what has been painted, used to skip unchanged cells.
    struct Cell {
        uint16_t ch;
        uint16_t attr;
    };
    Cell* shadow = nullptr;

    // Cursor blink state. The cell under the cursor is drawn inverted while the blink is on, and
    // its position is remembered so it can be restored to normal when the cursor moves or blinks off.
    int cursorRow = -1;
    int cursorCol = -1;
    bool cursorDrawn = false;
    bool blinkOn = true;

    // Draws the line above the grid too, at frame y originY - cellHeight, for scrolling by part of a row
    bool renderRowAbove = false;
    bool cursorBlink = true;
    tt::settings::terminal::CursorStyle cursorStyle = tt::settings::terminal::CursorStyle::Block;
    uint32_t lastBlinkMs = 0;

    int cols = 0;
    int rowCount = 0;

    BinFont* font = nullptr;
    /** Alpha (0-255) of each printable ASCII glyph, cellWidth x cellHeight per glyph */
    uint8_t* glyphMasks = nullptr;

    // The colour of the frame around the grid, as last painted
    uint16_t marginColour = 0x0000;

    /**
     * Paints the frame around the grid in the background colour, if that colour changed.
     * @return true when it changed, which requires repainting every row
     */
    bool paintMargins();

    /** Rasterizes the printable ASCII glyphs into glyphMasks */
    bool createGlyphMasks();

    /**
     * Draws a glyph of the font into a cellWidth x cellHeight mask that is all zeroes.
     * @retval false the font has no such glyph, or it failed to draw
     */
    bool rasterizeGlyph(uint32_t codepoint, uint8_t* mask) const;

    /** The mask of a character: from glyphMasks for printable ASCII, otherwise from the glyph cache */
    const uint8_t* glyphMask(uint32_t codepoint);

    // Characters outside printable ASCII are rasterized on first use and kept in this cache. The
    // least recently used entry is replaced when it's full.
    struct CachedGlyph {
        uint32_t codepoint; // 0 when the entry is unused
        uint32_t lastUse;
    };
    CachedGlyph* glyphCache = nullptr;
    /** The masks of glyphCache's entries, cellWidth x cellHeight each */
    uint8_t* glyphCacheMasks = nullptr;
    uint32_t glyphCacheClock = 0;

    // Cell size on screen. Glyphs are drawn at native size, so this is derived from the font metrics.
    int cellWidth = 0;
    int cellHeight = 0;

    // Pixel offset of the grid within the frame. The cell size rarely divides the panel exactly,
    // so the remainder is split between opposite edges rather than left as a strip at one end.
    int originX = 0;
    int originY = 0;
};
