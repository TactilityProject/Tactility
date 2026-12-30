#include <Tactility/app/terminal/TerminalRenderer.h>

#include <Tactility/app/terminal/Scrollback.h>

#include <binfont/binfont.h>
#include <graphics/pixel_buffer.h>

#include <tactility/drivers/display.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/time.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

constexpr auto* TAG = "TermRender";

namespace {

// Half-period of the cursor blink: on for this long, then off for this long.
constexpr uint32_t CURSOR_BLINK_INTERVAL_MS = 500;

// Palette comes from vterm rather than being duplicated here, so a program that recolours the
// terminal (e.g. plasma) actually affects what appears. Index is vterm's 256 colour index.
inline uint16_t paletteColour(vterm_session_t* session, uint8_t index) {
    return vterm_palette_colour(session, index);
}

constexpr uint32_t FIRST_GLYPH = 0x20;
constexpr uint32_t LAST_GLYPH = 0x7E;
constexpr uint32_t NO_BREAK_SPACE = 0xA0;
constexpr int GLYPH_CACHE_SIZE = 64;

/** Draws a box in an empty mask, which shows where a character is that the font has no glyph for */
void drawMissingGlyph(uint8_t* mask, int width, int height) {
    const int left = 1;
    const int right = width - 2;
    const int top = height / 6;
    const int bottom = height - 1 - height / 6;
    if (right <= left || bottom <= top) {
        return;
    }
    for (int x = left; x <= right; x++) {
        mask[top * width + x] = 255;
        mask[bottom * width + x] = 255;
    }
    for (int y = top; y <= bottom; y++) {
        mask[y * width + left] = 255;
        mask[y * width + right] = 255;
    }
}

uint16_t blendRgb565(uint16_t foreground, uint16_t background, uint8_t alpha) {
    const uint32_t inverse = 255U - alpha;
    const uint32_t r = (((foreground >> 11) & 0x1FU) * alpha + ((background >> 11) & 0x1FU) * inverse + 127U) / 255U;
    const uint32_t g = (((foreground >> 5) & 0x3FU) * alpha + ((background >> 5) & 0x3FU) * inverse + 127U) / 255U;
    const uint32_t b = ((foreground & 0x1FU) * alpha + (background & 0x1FU) * inverse + 127U) / 255U;
    return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

} // namespace

bool TerminalRenderer::allocateCommon(Device* displayDevice) {
    return allocateCommon(displayDevice, display_get_color_format(displayDevice));
}

bool TerminalRenderer::allocateCommon(Device* displayDevice, enum DisplayColorFormat frameColorFormat) {
    display = displayDevice;
    monochrome = display_get_color_format(display) == DISPLAY_COLOR_FORMAT_MONOCHROME;

    if (font == nullptr) {
        LOG_E(TAG, "No font set");
        return false;
    }
    BinFontMetrics metrics;
    binfont_get_metrics(font, &metrics);
    BinFontGlyph reference;
    if (!binfont_get_glyph(font, 'M', &reference)) {
        LOG_E(TAG, "Font has no 'M' glyph");
        return false;
    }
    cellWidth = static_cast<int>((reference.advance_x16 + 8) >> 4);
    cellHeight = metrics.line_height;
    if (cellWidth <= 0 || cellHeight <= 0) {
        LOG_E(TAG, "Invalid cell size %dx%d", cellWidth, cellHeight);
        return false;
    }

    cols = frameWidth / cellWidth;
    rowCount = frameHeight / cellHeight;
    if (cols > VTERM_COLS) {
        cols = VTERM_COLS;
    }
    if (rowCount > VTERM_ROWS) {
        rowCount = VTERM_ROWS;
    }
    if (cols <= 0 || rowCount <= 0) {
        LOG_E(TAG, "Panel %dx%d is too small for a text grid", panelWidth, panelHeight);
        return false;
    }

    // The grid rarely divides the panel exactly, so the leftover is split between both edges
    // rather than left as dead space on one side.
    originX = (frameWidth - cols * cellWidth) / 2;
    originY = (frameHeight - rowCount * cellHeight) / 2;

    frameBuffer = pixel_buffer_create(frameColorFormat, frameWidth, cellHeight);
    if (frameBuffer == nullptr) {
        LOG_E(TAG, "Failed to allocate frame buffer");
        return false;
    }

    const MemoryPolicy policy { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    shadow = static_cast<Cell*>(memory_calloc_with_policy(static_cast<size_t>(cols) * rowCount, sizeof(Cell), &policy));
    if (shadow == nullptr) {
        LOG_E(TAG, "Failed to allocate shadow grid");
        pixel_buffer_free(frameBuffer);
        frameBuffer = nullptr;
        return false;
    }

    if (!createGlyphMasks()) {
        LOG_E(TAG, "Failed to rasterize glyphs");
        memory_free(shadow);
        shadow = nullptr;
        pixel_buffer_free(frameBuffer);
        frameBuffer = nullptr;
        return false;
    }

    return true;
}

bool TerminalRenderer::createGlyphMasks() {
    const size_t mask_size = static_cast<size_t>(cellWidth) * cellHeight;
    const MemoryPolicy policy { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
    glyphMasks = static_cast<uint8_t*>(memory_calloc_with_policy(static_cast<size_t>(LAST_GLYPH - FIRST_GLYPH + 1), mask_size, &policy));
    if (glyphMasks == nullptr) {
        return false;
    }

    for (uint32_t character = FIRST_GLYPH; character <= LAST_GLYPH; character++) {
        uint8_t* mask = glyphMasks + (character - FIRST_GLYPH) * mask_size;
        if (!rasterizeGlyph(character, mask)) {
            memset(mask, 0, mask_size);
        }
    }

    glyphCache = static_cast<CachedGlyph*>(memory_calloc_with_policy(GLYPH_CACHE_SIZE, sizeof(CachedGlyph), &policy));
    glyphCacheMasks = static_cast<uint8_t*>(memory_calloc_with_policy(GLYPH_CACHE_SIZE, mask_size, &policy));
    glyphCacheClock = 0;
    if (glyphCache == nullptr || glyphCacheMasks == nullptr) {
        memory_free(glyphMasks);
        glyphMasks = nullptr;
        memory_free(glyphCache);
        glyphCache = nullptr;
        memory_free(glyphCacheMasks);
        glyphCacheMasks = nullptr;
        return false;
    }
    return true;
}

bool TerminalRenderer::rasterizeGlyph(uint32_t codepoint, uint8_t* mask) const {
    BinFontGlyph glyph;
    if (!binfont_get_glyph(font, codepoint, &glyph)) {
        return false;
    }
    if (glyph.width == 0 || glyph.height == 0) {
        // A glyph without pixels, such as a space
        return true;
    }
    std::vector<uint8_t> bitmap(static_cast<size_t>(glyph.width) * glyph.height);
    if (binfont_get_glyph_bitmap(font, &glyph, bitmap.data(), glyph.width) != ERROR_NONE) {
        return false;
    }

    // Glyphs are cropped to their cell
    BinFontMetrics metrics;
    binfont_get_metrics(font, &metrics);
    const int top = metrics.ascent - (glyph.y + glyph.height);
    for (int row = 0; row < glyph.height; row++) {
        const int cell_row = top + row;
        if (cell_row < 0 || cell_row >= cellHeight) {
            continue;
        }
        for (int column = 0; column < glyph.width; column++) {
            const int cell_column = glyph.x + column;
            if (cell_column >= 0 && cell_column < cellWidth) {
                mask[cell_row * cellWidth + cell_column] = bitmap[row * glyph.width + column];
            }
        }
    }
    return true;
}

const uint8_t* TerminalRenderer::glyphMask(uint32_t codepoint) {
    const size_t mask_size = static_cast<size_t>(cellWidth) * cellHeight;
    // Control characters and unwritten cells show as a space
    if (codepoint < FIRST_GLYPH || codepoint == NO_BREAK_SPACE) {
        codepoint = ' ';
    }
    if (codepoint <= LAST_GLYPH) {
        return glyphMasks + (codepoint - FIRST_GLYPH) * mask_size;
    }

    glyphCacheClock++;
    int replaced = 0;
    for (int i = 0; i < GLYPH_CACHE_SIZE; i++) {
        if (glyphCache[i].codepoint == codepoint) {
            glyphCache[i].lastUse = glyphCacheClock;
            return glyphCacheMasks + i * mask_size;
        }
        // Unused entries have the lowest lastUse, so they're replaced first
        if (glyphCache[i].lastUse < glyphCache[replaced].lastUse) {
            replaced = i;
        }
    }

    uint8_t* mask = glyphCacheMasks + replaced * mask_size;
    memset(mask, 0, mask_size);
    if (!rasterizeGlyph(codepoint, mask)) {
        memset(mask, 0, mask_size);
        drawMissingGlyph(mask, cellWidth, cellHeight);
    }
    glyphCache[replaced] = CachedGlyph { codepoint, glyphCacheClock };
    return mask;
}

void TerminalRenderer::freeCommon() {
    if (frameBuffer != nullptr) {
        pixel_buffer_free(frameBuffer);
        frameBuffer = nullptr;
    }
    if (fullFrameBuffer != nullptr) {
        pixel_buffer_free(fullFrameBuffer);
        fullFrameBuffer = nullptr;
    }
    fullFrameRequired = false;
    fullFrameDirty = false;
    memory_free(shadow);
    shadow = nullptr;
    memory_free(glyphMasks);
    glyphMasks = nullptr;
    memory_free(glyphCache);
    glyphCache = nullptr;
    memory_free(glyphCacheMasks);
    glyphCacheMasks = nullptr;
    usingHwFrameBuffer = false;
    pixel_buffer_free(hwFrameBuffers[0]);
    pixel_buffer_free(hwFrameBuffers[1]);
    hwFrameBuffers[0] = nullptr;
    hwFrameBuffers[1] = nullptr;
    display = nullptr;
}

bool TerminalRenderer::acquireHwDoubleBuffer() {
    if (display_get_frame_buffer_count(display) != 2) {
        return false;
    }
    void* fb0 = nullptr;
    void* fb1 = nullptr;
    display_get_frame_buffer(display, 0, &fb0);
    display_get_frame_buffer(display, 1, &fb1);
    if (fb0 == nullptr || fb1 == nullptr) {
        return false;
    }

    const enum DisplayColorFormat colorFormat = display_get_color_format(display);
    hwFrameBuffers[0] = pixel_buffer_wrap(fb0, colorFormat, panelWidth, panelHeight, 0);
    hwFrameBuffers[1] = pixel_buffer_wrap(fb1, colorFormat, panelWidth, panelHeight, 0);
    if (hwFrameBuffers[0] == nullptr || hwFrameBuffers[1] == nullptr) {
        pixel_buffer_free(hwFrameBuffers[0]);
        pixel_buffer_free(hwFrameBuffers[1]);
        hwFrameBuffers[0] = nullptr;
        hwFrameBuffers[1] = nullptr;
        return false;
    }
    usingHwFrameBuffer = true;
    backBufferIndex = 1;

    pixel_buffer_clear(hwFrameBuffers[0]);
    pixel_buffer_clear(hwFrameBuffers[1]);
    pixel_buffer_msync(hwFrameBuffers[0], 0, 0, panelWidth, panelHeight);
    pixel_buffer_msync(hwFrameBuffers[1], 0, 0, panelWidth, panelHeight);
    LOG_I(TAG, "Using hardware double buffering");
    return true;
}

void TerminalRenderer::clearPanelOnce() {
    if (frameBuffer == nullptr) {
        return;
    }

    pixel_buffer_clear(frameBuffer);

    for (int y = 0; y < frameHeight; y += cellHeight) {
        currentRowYOffset = y;
        present(y, std::min(frameHeight, y + cellHeight));
    }
    currentRowYOffset = 0;
    marginColour = 0x0000;

    finishFrame();
}

bool TerminalRenderer::paintMargins() {
    uint16_t colour = paletteColour(session, VTERM_ATTR_BG(VTERM_DEFAULT_ATTR));
    if (monochrome && colour != 0x0000) {
        colour = 0xFFFF;
    }
    if (colour == marginColour) {
        return false;
    }
    marginColour = colour;

    // The rows are painted into this buffer too, but only their cells, so they keep this colour at the left and right
    for (int y = 0; y < cellHeight; y++) {
        for (int x = 0; x < frameWidth; x++) {
            pixel_buffer_set_pixel_rgb565(frameBuffer, x, y, colour, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);
        }
    }
    const auto presentMargin = [this](int yStart, int yEnd) {
        for (int y = yStart; y < yEnd; y += cellHeight) {
            present(y, std::min(yEnd, y + cellHeight));
        }
    };
    presentMargin(0, originY);
    presentMargin(originY + rowCount * cellHeight, frameHeight);
    return true;
}

bool TerminalRenderer::allocateFullFrameBufferIfNeeded() {
    fullFrameRequired = monochrome ||
        display_has_capability(display, DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME) ||
        display_has_capability(display, DISPLAY_CAPABILITY_REQUIRES_FULL_WIDTH) ||
        display_has_capability(display, DISPLAY_CAPABILITY_REQUIRES_EVEN_AREA);
    if (!fullFrameRequired || usingHwFrameBuffer) {
        return true;
    }

    fullFrameBuffer = pixel_buffer_create(display_get_color_format(display), panelWidth, panelHeight);
    if (fullFrameBuffer == nullptr) {
        LOG_E(TAG, "Failed to allocate full-frame buffer");
        return false;
    }
    return true;
}

void TerminalRenderer::ensureBackBufferSeeded() {
    if (!usingHwFrameBuffer || hwBufferDirty) {
        return;
    }
    pixel_buffer_blit(hwFrameBuffers[backBufferIndex], 0, 0, hwFrameBuffers[1 - backBufferIndex], 0, 0, panelWidth, panelHeight, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);
    pixel_buffer_msync(hwFrameBuffers[backBufferIndex], 0, 0, panelWidth, panelHeight);
}

void TerminalRenderer::presentRegion(PixelBuffer* src, int regionX, int regionY, int regionW, int regionH) {
    if (usingHwFrameBuffer) {
        ensureBackBufferSeeded();
        pixel_buffer_blit(hwFrameBuffers[backBufferIndex], regionX, regionY, src, 0, 0, regionW, regionH, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);
        pixel_buffer_msync(hwFrameBuffers[backBufferIndex], regionX, regionY, regionW, regionH);
        hwBufferDirty = true;
    } else if (fullFrameRequired) {
        // No seeding needed here, unlike the hw double buffer: there's only one such buffer, so
        // it stays correct incrementally across calls.
        pixel_buffer_blit(fullFrameBuffer, regionX, regionY, src, 0, 0, regionW, regionH, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);
        fullFrameDirty = true;
    } else {
        display_draw_bitmap(display, regionX, regionY, regionX + regionW, regionY + regionH, pixel_buffer_get_data(src));
    }
}

void TerminalRenderer::finishFrame() {
    if (usingHwFrameBuffer && hwBufferDirty) {
        display_draw_bitmap(display, 0, 0, panelWidth, panelHeight, pixel_buffer_get_data(hwFrameBuffers[backBufferIndex]));
        backBufferIndex = 1 - backBufferIndex;
        hwBufferDirty = false;
    } else if (fullFrameRequired && fullFrameDirty) {
        display_draw_bitmap(display, 0, 0, panelWidth, panelHeight, pixel_buffer_get_data(fullFrameBuffer));
        fullFrameDirty = false;
    }
}

void TerminalRenderer::paintCell(int row, int col, uint16_t ch, uint16_t attr) {
    const uint16_t fg = paletteColour(session, VTERM_ATTR_FG(attr));
    const uint16_t bg = paletteColour(session, VTERM_ATTR_BG(attr));

    const int pixelY = originY + row * cellHeight - currentRowYOffset;
    const int pixelX = originX + col * cellWidth;

    const uint8_t* mask = glyphMask(ch);
    for (int y = 0; y < cellHeight; y++) {
        for (int x = 0; x < cellWidth; x++) {
            const uint8_t alpha = mask[y * cellWidth + x];
            uint16_t colour = alpha == 0 ? bg : (alpha == 255 ? fg : blendRgb565(fg, bg, alpha));
            // Any non-black colour is ink-on, also when the frame buffer is RGB565 for LVGL to convert by luminance
            if (monochrome && colour != 0x0000) {
                colour = 0xFFFF;
            }
            pixel_buffer_set_pixel_rgb565(frameBuffer, pixelX + x, pixelY + y, colour, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);
        }
    }
}

void TerminalRenderer::paintCursor(int row, int col) {
    if (shadow == nullptr) {
        return;
    }

    // From the shadow, not vterm's grid directly, since it reflects what render() actually drew
    // this frame (e.g. a row served from scrollback).
    const Cell& cell = shadow[row * cols + col];

    if (cursorStyle == tt::settings::terminal::CursorStyle::Block) {
        // Swapped fg/bg reads as a block cursor over whatever is there.
        const uint16_t inverted = VTERM_ATTR(VTERM_ATTR_BG(cell.attr), VTERM_ATTR_FG(cell.attr));
        paintCell(row, col, cell.ch, inverted);
        return;
    }

    paintCell(row, col, cell.ch, cell.attr);

    // An underline or bar in the text colour, an eighth of the cell thick
    const bool underline = cursorStyle == tt::settings::terminal::CursorStyle::Underline;
    const int width = underline ? cellWidth : std::max(1, cellWidth / 8);
    const int height = underline ? std::max(1, cellHeight / 8) : cellHeight;
    const int pixelX = originX + col * cellWidth;
    const int pixelY = originY + row * cellHeight - currentRowYOffset + cellHeight - height;
    uint16_t colour = paletteColour(session, VTERM_ATTR_FG(cell.attr));
    if (monochrome && colour != 0x0000) {
        colour = 0xFFFF;
    }
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            pixel_buffer_set_pixel_rgb565(frameBuffer, pixelX + x, pixelY + y, colour, PIXEL_BUFFER_CONVERSION_EXACT_BLACK);
        }
    }
}

void TerminalRenderer::render(bool force) {
    struct FrameGuard {
        TerminalRenderer& renderer;
        explicit FrameGuard(TerminalRenderer& renderer) : renderer(renderer) { renderer.beginFrame(); }
        ~FrameGuard() { renderer.endFrame(); }
    } frameGuard(*this);

    const vterm_cell_t* cells = vterm_get_direct_buffer(session);
    if (cells == nullptr || frameBuffer == nullptr || shadow == nullptr) {
        return;
    }

    // Every row includes the margins at its left and right
    if (paintMargins()) {
        force = true;
    }

    // vterm tracks whether the active VT's cells or cursor changed since the last call; when
    // neither that nor a forced repaint applies, rows the cursor doesn't touch skip the
    // comparison scan below entirely.
    const bool textDirty = force || vterm_take_dirty(session);

    // Where to undo the cursor, if drawn: its position last frame, captured before this frame's
    // blink/move below can change it. Its attributes were never written to the shadow, so
    // leaving it would strand an inverted block that always compares equal.
    const bool undrawCursor = cursorDrawn && cursorRow >= 0 && cursorRow < rowCount && cursorCol >= 0 && cursorCol < cols;
    const int undrawRow = cursorRow;
    const int undrawCol = cursorCol;

    // Advance the blink on wall-clock time, so the rate doesn't depend on how often render() runs.
    const uint32_t now = get_micros_since_boot() / 1000;
    if (cursorBlink && now - lastBlinkMs >= CURSOR_BLINK_INTERVAL_MS) {
        lastBlinkMs = now;
        blinkOn = !blinkOn;
    }

    int redrawCol = 0;
    int redrawRow = 0;
    int visible = 0;
    vterm_get_cursor(session, vterm_get_active(session), &redrawCol, &redrawRow, &visible);

    // Typing should not make the cursor flicker off mid-keystroke, so restart the blink cycle
    // whenever it moves: the cursor is then solid for a full interval at its new position.
    if (redrawRow != cursorRow || redrawCol != cursorCol) {
        cursorRow = redrawRow;
        cursorCol = redrawCol;
        blinkOn = true;
        lastBlinkMs = now;
    }

    // No cursor while looking at history: it marks where typing goes, which is on the live screen.
    const int viewOffset = scrollback != nullptr ? scrollback->offset() : 0;
    if (viewOffset > 0) {
        visible = 0;
    }

    const bool redrawCursor = visible && blinkOn && redrawRow >= 0 && redrawRow < rowCount && redrawCol >= 0 && redrawCol < cols;

    if (!textDirty && !undrawCursor && !redrawCursor) {
        return;
    }

    // Scratch row used when a line comes from scrollback rather than from the live terminal.
    vterm_cell_t historyRow[VTERM_COLS];

    if (renderRowAbove && textDirty) {
        if (scrollback == nullptr || !scrollback->rowForDisplay(-1, rowCount, historyRow)) {
            for (int col = 0; col < cols; col++) {
                historyRow[col] = vterm_cell_t { ' ', VTERM_DEFAULT_ATTR };
            }
        }
        currentRowYOffset = originY - cellHeight;
        for (int col = 0; col < cols; col++) {
            paintCell(-1, col, historyRow[col].ch, historyRow[col].attr);
        }
        present(currentRowYOffset, currentRowYOffset + cellHeight);
    }

    for (int row = 0; row < rowCount; row++) {
        const bool touchesCursor = (undrawCursor && undrawRow == row) || (redrawCursor && redrawRow == row);
        if (!textDirty && !touchesCursor) {
            continue;
        }

        // While the view is scrolled back, the upper rows are served from history and the rest
        // show the top of the live screen, moved down by the scroll offset.
        const bool fromHistory = scrollback != nullptr && scrollback->rowForDisplay(row, rowCount, historyRow);
        const vterm_cell_t* source = fromHistory ? historyRow : &cells[std::max(0, row - viewOffset) * VTERM_COLS];

        bool rowChanged = force || touchesCursor;
        if (!rowChanged) {
            // Cheap comparison-only pass: an idle row costs just this, no painting.
            for (int col = 0; col < cols; col++) {
                const Cell& previous = shadow[row * cols + col];
                if (source[col].ch != previous.ch || source[col].attr != previous.attr) {
                    rowChanged = true;
                    break;
                }
            }
        }
        if (!rowChanged) {
            continue;
        }

        currentRowYOffset = originY + row * cellHeight;

        if (undrawCursor && undrawRow == row) {
            const vterm_cell_t& under = cells[undrawRow * VTERM_COLS + undrawCol];
            paintCell(undrawRow, undrawCol, under.ch, under.attr);
            cursorDrawn = false;
        }

        // frameBuffer is reused for every row, so every cell must be repainted here, not just the
        // ones that differ from shadow, or an unpainted cell presents the previous row's pixels.
        for (int col = 0; col < cols; col++) {
            const uint16_t ch = source[col].ch;
            const uint16_t attr = source[col].attr;
            paintCell(row, col, ch, attr);
            shadow[row * cols + col] = Cell { ch, attr };
        }

        if (redrawCursor && redrawRow == row) {
            paintCursor(redrawRow, redrawCol);
            cursorDrawn = true;
        }

        present(currentRowYOffset, currentRowYOffset + cellHeight);
    }

    finishFrame();
}
