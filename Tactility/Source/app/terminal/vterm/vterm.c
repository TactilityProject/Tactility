/*
* vterm.c - Virtual Terminal Manager (Zero Copy / Swap Architecture)
* 
* Memory Architecture:
* - iram_buffer: 19KB buffer of the active VT, in PSRAM when available. The Display reads this.
* - cells: Pointer in vterm_t. Points to iram_buffer (Active) or storage_cells (Inactive).
* - storage_cells: PSRAM buffers for inactive VTs.
* 
* On Switch:
* 1. Copy iram_buffer -> old_vt->storage_cells (Save state)
* 2. Copy new_vt->storage_cells -> iram_buffer (Load state)
*/

#include <Tactility/app/terminal/vterm/vterm.h>
#include <tactility/freertos/freertos.h>
#include <tactility/freertos/queue.h>
#include <tactility/freertos/semphr.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/memory.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define INPUT_QUEUE_SIZE    64
#define BUFFER_SIZE_BYTES   (VTERM_ROWS * VTERM_COLS * sizeof(vterm_cell_t))

/* The cursor position and colours saved by DECSC, or when the alternate screen is shown */
typedef struct {
    int x;
    int y;
    uint16_t attr;
    int bold;
    int reverse;
    int fg_standard;
} vterm_saved_cursor_t;

typedef struct {
    // The session that this VT is part of
    vterm_session_t *session;

    // If this VT is active, this points to iram_buffer.
    // If inactive, this points to storage_cells.
    vterm_cell_t *cells;

    // Backing store in PSRAM (holds state when VT is not active)
    vterm_cell_t *storage_cells;

    int cursor_x;
    int cursor_y;
    int cursor_visible;    // 1 = show, 0 = hidden (DECTCEM)
    uint16_t current_attr;  // See VTERM_ATTR()

    QueueHandle_t input_queue;
    SemaphoreHandle_t mutex;

    // Escape parsing
    int escape_state;
    char escape_buf[64];
    int escape_len;
    // Set when a control sequence didn't fit escape_buf, so it is ignored rather than misread
    int escape_overflow;

    // UTF-8 decoding: the bits of the codepoint so far, the continuation bytes still expected, and
    // the smallest codepoint that the length of the sequence may encode
    uint32_t utf8_codepoint;
    int utf8_remaining;
    uint32_t utf8_minimum;

    int bold;           // SGR 1: VTERM_BRIGHT when set, so colours 0-7 select their bright variant
    int fg_standard;    // The foreground is a standard colour (SGR 30-37 or 39), which bold brightens
    int reverse;        // SGR 7: printed characters have their foreground and background swapped
    int autowrap;       // DECAWM: printing past the last column continues on the next row
    int application_cursor_keys; // DECCKM: the arrow keys send ESC O instead of ESC [
    char charsets[2];   // The final bytes of the G0 and G1 designations: '0' is DEC line drawing
    int shift_out;      // SO selected G1, SI selects G0 again
    uint32_t last_char; // Repeated by REP

    // Saved by DECSC, restored by DECRC
    vterm_saved_cursor_t saved;
    // Saved when the alternate screen is shown with mode 1049, restored when it is hidden
    vterm_saved_cursor_t alternate_saved;

    // While the alternate screen is shown: the cells of the normal screen. Otherwise NULL.
    vterm_cell_t *normal_screen;

    /*
     * Deferred wrap, as a real terminal does it.
     *
     * Writing the last column of a row used to move the cursor to the next line immediately, which
     * meant filling the bottom-right cell scrolled the screen - so anything drawing a full-width
     * bar on the last row had to leave that cell blank, and the gap was visible.
     *
     * Instead the cursor stays put and this is set. The wrap only happens if another printable
     * character actually arrives, so a bar that ends exactly at the edge never scrolls anything.
     */
    int pending_wrap;

    /* Scroll region (DECSTBM, ESC[top;bottom r): line feeds, IND, RI, IL and DL only move rows
     * scroll_top up to (not including) scroll_bottom. scroll_bottom 0 means the whole screen. */
    int scroll_top;
    int scroll_bottom;

} vterm_t;

enum {
    ESCAPE_NONE = 0,
    ESCAPE_ESC,          // After ESC
    ESCAPE_CSI,          // After ESC [, until the final byte
    ESCAPE_INTERMEDIATE, // After ESC and an intermediate byte (e.g. ESC ( B), until the final byte
    ESCAPE_STRING,       // OSC, DCS, APC, PM or SOS: ignored until BEL or ST
    ESCAPE_STRING_ESC,   // After ESC in a string, which may start ST (ESC \)
};

struct vterm_session {
    // The single "Hot" buffer used by the display and the active writer
    // Must be 32-bit aligned for the optimized renderer
    vterm_cell_t *iram_buffer;

    vterm_t *vterms;
    volatile int active_vt;

    // Set whenever a write or switch touches the active VT's visible content; vterm_take_dirty()
    // reads and clears it. Best-effort (no lock): a write racing a read can at worst cost one extra,
    // harmless render pass next tick, never a missed one, since a set is never cleared except by the
    // reader consuming it.
    volatile bool dirty;

    /* Tactility: called with the top line still intact, just before it scrolls off. Lets the
     * shell keep a scrollback history without vterm having to own one. */
    void (*scroll_callback)(void *context);
    void *scroll_context;

    void (*on_switch_cb)(int new_vt);
    void (*on_input_cb)(void *context);
    void *on_input_context;
    // Held while the input callback is replaced or invoked, so replacing it waits for a call in progress.
    struct Mutex input_cb_mux;

    // Per-task size override (for SSH sessions with different terminal dimensions)
    TaskHandle_t size_override_task;
    int size_override_rows;
    int size_override_cols;

    // Hotkey detection
    char esc_buf[16];
    int esc_len;
    TickType_t esc_start;
    // Guards flushing esc_buf
    struct Mutex input_mux;

    uint16_t palette[16];

    int graphics_mode_active;
    int saved_active_vt;
};

void vterm_set_scroll_callback(vterm_session_t *session, void (*callback)(void *context), void *context) {
    session->scroll_callback = callback;
    session->scroll_context = context;
}

/*
 * How many rows the writing task should treat as the bottom of the screen.
 *
 * VTERM_ROWS is the compiled-in buffer height - sized for the largest panel this firmware might
 * run on, not necessarily this one. vterm_set_size_override() tells vterm the real, usually
 * smaller, drawable size for the calling task; scroll-triggering logic must consult this rather
 * than VTERM_ROWS directly, or a panel with fewer rows never scrolls until the cursor reaches row
 * VTERM_ROWS - by which point far more than a screenful has already been written off the bottom,
 * invisibly, with nothing to show for it.
 */
static int effective_rows(const vterm_t *vt) {
    int rows;
    vterm_get_size(vt->session, &rows, NULL);
    return rows;
}

/* Same idea as effective_rows(), but for columns: wrap-triggering logic must consult this rather
 * than VTERM_COLS directly, or a panel with fewer columns never wraps until the cursor reaches
 * column VTERM_COLS - by which point text has been written off the right edge of the visible
 * grid, invisibly, instead of wrapping onto the next line. */
static int effective_cols(const vterm_t *vt) {
    int cols;
    vterm_get_size(vt->session, NULL, &cols);
    return cols;
}

// Forward declarations
static void vterm_clear_internal(vterm_t *vt);
static void vterm_save_cursor(vterm_t *vt, vterm_saved_cursor_t *saved);

// ============ Internal Functions ============

// Scroll the entire screen up by 1 line
static void vterm_scroll(vterm_t *vt)
{
    /* Tactility: hand the top line to the scrollback history before it is overwritten. This is the
     * only point at which a line is lost, so it is the only hook needed. The callback is optional -
     * vterm works exactly as before when none is installed. */
    // The alternate screen has no history
    if (vt->cells == vt->session->iram_buffer && vt->normal_screen == NULL && vt->session->scroll_callback) {
        vt->session->scroll_callback(vt->session->scroll_context);
    }

    const int rows = effective_rows(vt);

    // Move lines 1..N-1 to 0..N-2
    // Calculate size of (ROWS - 1) lines
    size_t block_size = (rows - 1) * VTERM_COLS * sizeof(vterm_cell_t);

    // memmove is safe for overlapping regions
    memmove(&vt->cells[0], &vt->cells[VTERM_COLS], block_size);

    // Clear last line
    vterm_cell_t *last_line = &vt->cells[(rows - 1) * VTERM_COLS];
    for (int x = 0; x < VTERM_COLS; x++) {
        last_line[x].ch = ' ';
        last_line[x].attr = VTERM_DEFAULT_ATTR;
    }
    vt->cursor_y = rows - 1;
}

/* Exclusive end row of the scroll region, within the visible rows. */
static int region_bottom(const vterm_t *vt)
{
    const int rows = effective_rows(vt);
    return (vt->scroll_bottom > 0 && vt->scroll_bottom < rows) ? vt->scroll_bottom : rows;
}

static void clear_rows(vterm_t *vt, int from, int to)
{
    for (int y = from; y < to; y++) {
        vterm_cell_t *row = &vt->cells[y * VTERM_COLS];
        for (int x = 0; x < VTERM_COLS; x++) {
            row[x].ch = ' ';
            row[x].attr = VTERM_DEFAULT_ATTR;
        }
    }
}

/* Moves the scroll region's rows up by one and clears its last row. The whole screen scrolls
 * through vterm_scroll(), so its top line still reaches the scrollback history. */
static void vterm_scroll_region_up(vterm_t *vt)
{
    const int top = vt->scroll_top;
    const int bottom = region_bottom(vt);
    if (top == 0 && bottom == effective_rows(vt)) {
        vterm_scroll(vt);
        return;
    }
    if (bottom - top > 1) {
        memmove(&vt->cells[top * VTERM_COLS], &vt->cells[(top + 1) * VTERM_COLS],
                (bottom - top - 1) * VTERM_COLS * sizeof(vterm_cell_t));
    }
    clear_rows(vt, bottom - 1, bottom);
}

/* Moves the scroll region's rows down by one and clears its first row. */
static void vterm_scroll_region_down(vterm_t *vt)
{
    const int top = vt->scroll_top;
    const int bottom = region_bottom(vt);
    if (bottom - top > 1) {
        memmove(&vt->cells[(top + 1) * VTERM_COLS], &vt->cells[top * VTERM_COLS],
                (bottom - top - 1) * VTERM_COLS * sizeof(vterm_cell_t));
    }
    clear_rows(vt, top, top + 1);
}

/* Moves the cursor down one row. At the bottom of the scroll region, the region scrolls instead.
 * Below the region, the cursor stops at the last row. */
static void vterm_line_feed(vterm_t *vt)
{
    if (vt->cursor_y == region_bottom(vt) - 1) {
        vterm_scroll_region_up(vt);
    } else if (vt->cursor_y < effective_rows(vt) - 1) {
        vt->cursor_y++;
    }
}

#define REPLACEMENT_CHARACTER 0xFFFD
// Parameters of a control sequence beyond this count are ignored
#define MAX_PARAMS 16

// The intensities of the 6 levels of each component of the 256 colour palette's colour cube
static const uint8_t CUBE_LEVELS[6] = { 0, 95, 135, 175, 215, 255 };

static void clear_cells(vterm_cell_t *cells, int count, uint16_t attr)
{
    for (int i = 0; i < count; i++) {
        cells[i].ch = ' ';
        cells[i].attr = attr;
    }
}

/* The colours of printed characters: the current ones, swapped while reverse video is on. */
static uint16_t print_attr(const vterm_t *vt)
{
    if (!vt->reverse) {
        return vt->current_attr;
    }
    return VTERM_ATTR(VTERM_ATTR_BG(vt->current_attr), VTERM_ATTR_FG(vt->current_attr));
}

/* The characters of the DEC Special Graphics set for 0x5F to 0x7E */
static const uint16_t LINE_DRAWING[32] = {
    0x00A0, 0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0,
    0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C,
    0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534,
    0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7,
};

static int uses_line_drawing(const vterm_t *vt)
{
    return vt->charsets[vt->shift_out] == '0';
}

static void vterm_print(vterm_t *vt, uint32_t codepoint)
{
    /*
     * Resolve a wrap left pending by the previous character.
     *
     * Only a printable character actually causes the wrap - a newline, carriage return or escape
     * sequence supersedes it, which is exactly why the wrap is deferred rather than done when the
     * last column was written.
     */
    if (vt->pending_wrap) {
        vt->pending_wrap = 0;
        vt->cursor_x = 0;
        vterm_line_feed(vt);
    }

    if (codepoint >= 0x5F && codepoint <= 0x7E && uses_line_drawing(vt)) {
        codepoint = LINE_DRAWING[codepoint - 0x5F];
    }

    // Cells hold the Basic Multilingual Plane only (ADR 0022)
    if (codepoint > 0xFFFF) {
        codepoint = REPLACEMENT_CHARACTER;
    }

    vterm_cell_t *cell = &vt->cells[vt->cursor_y * VTERM_COLS + vt->cursor_x];
    cell->ch = (uint16_t)codepoint;
    cell->attr = print_attr(vt);
    vt->last_char = codepoint;

    if (vt->cursor_x + 1 < effective_cols(vt)) {
        vt->cursor_x++;
    } else if (vt->autowrap) {
        // Last column written: stay here and wrap only if something else arrives.
        vt->pending_wrap = 1;
    }
}

/* Executes a C0 control character. Others than these are ignored. */
static void vterm_control(vterm_t *vt, char c)
{
    switch (c) {
    case '\n':
        vt->pending_wrap = 0;
        vt->cursor_x = 0;
        vterm_line_feed(vt);
        break;
    case '\r':
        vt->pending_wrap = 0;
        vt->cursor_x = 0;
        break;
    case '\b':
        vt->pending_wrap = 0;
        if (vt->cursor_x > 0) {
            vt->cursor_x--;
        }
        break;
    case '\t': {
        vt->pending_wrap = 0;
        vterm_cell_t *cell = &vt->cells[vt->cursor_y * VTERM_COLS + vt->cursor_x];
        do {
            cell->ch = ' ';
            cell->attr = print_attr(vt);
            cell++;
            vt->cursor_x++;
        } while (vt->cursor_x < effective_cols(vt) && (vt->cursor_x % 8) != 0);
        if (vt->cursor_x >= effective_cols(vt)) {
            // Park at the last column with the wrap deferred, rather than moving off the row.
            vt->cursor_x = effective_cols(vt) - 1;
            vt->pending_wrap = vt->autowrap;
        }
        break;
    }
    case '\016':
        // SO
        vt->shift_out = 1;
        break;
    case '\017':
        // SI
        vt->shift_out = 0;
        break;
    default:
        break;
    }
}

static void vterm_clear_internal(vterm_t *vt)
{
    clear_cells(vt->cells, VTERM_ROWS * VTERM_COLS, VTERM_DEFAULT_ATTR);

    vt->cursor_x = 0;
    vt->cursor_y = 0;
    vt->cursor_visible = 1;  // Cursor visible by default
    vt->current_attr = VTERM_DEFAULT_ATTR;
    vt->pending_wrap = 0;
    vt->bold = 0;
    vt->reverse = 0;
    vt->autowrap = 1;
    vt->application_cursor_keys = 0;
    vt->charsets[0] = 'B';
    vt->charsets[1] = 'B';
    vt->shift_out = 0;
    vt->fg_standard = 1;
    vterm_save_cursor(vt, &vt->saved);
    vt->alternate_saved = vt->saved;
}

/* DECSC */
static void vterm_save_cursor(vterm_t *vt, vterm_saved_cursor_t *saved)
{
    saved->x = vt->cursor_x;
    saved->y = vt->cursor_y;
    saved->attr = vt->current_attr;
    saved->bold = vt->bold;
    saved->reverse = vt->reverse;
    saved->fg_standard = vt->fg_standard;
}

/* DECRC */
static void vterm_restore_cursor(vterm_t *vt, const vterm_saved_cursor_t *saved)
{
    vt->cursor_x = saved->x < effective_cols(vt) ? saved->x : effective_cols(vt) - 1;
    vt->cursor_y = saved->y < effective_rows(vt) ? saved->y : effective_rows(vt) - 1;
    vt->current_attr = saved->attr;
    vt->bold = saved->bold;
    vt->reverse = saved->reverse;
    vt->fg_standard = saved->fg_standard;
    vt->pending_wrap = 0;
}

/* Shows the alternate screen, which full screen programs draw on so the normal screen is intact
 * when they exit. Showing it again, or hiding it while it is not shown, does nothing. */
static void vterm_set_alternate_screen(vterm_t *vt, int show, int save_cursor)
{
    if (show == (vt->normal_screen != NULL)) {
        return;
    }
    if (show) {
        const struct MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
        vt->normal_screen = (vterm_cell_t *)memory_alloc_with_policy(BUFFER_SIZE_BYTES, &policy);
        if (vt->normal_screen == NULL) {
            return;
        }
        if (save_cursor) {
            vterm_save_cursor(vt, &vt->alternate_saved);
        }
        memcpy(vt->normal_screen, vt->cells, BUFFER_SIZE_BYTES);
        clear_cells(vt->cells, VTERM_ROWS * VTERM_COLS, vt->current_attr);
    } else {
        memcpy(vt->cells, vt->normal_screen, BUFFER_SIZE_BYTES);
        memory_free(vt->normal_screen);
        vt->normal_screen = NULL;
        if (save_cursor) {
            vterm_restore_cursor(vt, &vt->alternate_saved);
        }
    }
}

/* RIS */
static void vterm_reset(vterm_t *vt)
{
    vterm_set_alternate_screen(vt, 0, 0);
    vterm_clear_internal(vt);
    vt->scroll_top = 0;
    vt->scroll_bottom = 0;
}

/* Parses the ';' or ':' separated numbers of a control sequence. An omitted number is 0.
 * subparams, when not NULL, tells for each parameter whether it follows a ':', which makes it a
 * subparameter of the one before (e.g. 38:5:208).
 * @return the number of parameters, 0 when there are none */
static int parse_params(const char *text, int *params, bool *subparams)
{
    if (*text == '\0') {
        return 0;
    }
    int count = 0;
    int value = 0;
    bool subparam = false;
    for (const char *p = text;; p++) {
        if (*p >= '0' && *p <= '9') {
            if (value < 100000) {
                value = value * 10 + (*p - '0');
            }
        } else {
            if (count < MAX_PARAMS) {
                if (subparams != NULL) {
                    subparams[count] = subparam;
                }
                params[count++] = value;
            }
            value = 0;
            subparam = (*p == ':');
            if (*p == '\0') {
                break;
            }
        }
    }
    return count;
}

/* The parameter at index, or fallback when it is omitted or 0. */
static int param_or(const int *params, int count, int index, int fallback)
{
    return (index < count && params[index] > 0) ? params[index] : fallback;
}

static int clamp_component(int value)
{
    return value < 0 ? 0 : (value > 255 ? 255 : value);
}

static int square_distance(int r1, int g1, int b1, int r2, int g2, int b2)
{
    return (r1 - r2) * (r1 - r2) + (g1 - g2) * (g1 - g2) + (b1 - b2) * (b1 - b2);
}

/* The index of the 256 colour palette's cube or grey ramp that is closest to a truecolor colour */
static uint8_t rgb_to_index(int r, int g, int b)
{
    r = clamp_component(r);
    g = clamp_component(g);
    b = clamp_component(b);

    // The cube level closest to each component
    int levels[3];
    const int components[3] = { r, g, b };
    for (int i = 0; i < 3; i++) {
        const int value = components[i];
        levels[i] = value < 48 ? 0 : (value < 115 ? 1 : (value - 35) / 40);
    }
    const int cube_r = CUBE_LEVELS[levels[0]];
    const int cube_g = CUBE_LEVELS[levels[1]];
    const int cube_b = CUBE_LEVELS[levels[2]];

    // The grey ramp is 8, 18, ... 238
    const int average = (r + g + b) / 3;
    int grey_index = average > 238 ? 23 : (average < 8 ? 0 : (average - 3) / 10);
    if (grey_index > 23) grey_index = 23;
    const int grey = 8 + 10 * grey_index;

    if (square_distance(r, g, b, grey, grey, grey) < square_distance(r, g, b, cube_r, cube_g, cube_b)) {
        return (uint8_t)(232 + grey_index);
    }
    return (uint8_t)(16 + 36 * levels[0] + 6 * levels[1] + levels[2]);
}

static void vterm_apply_sgr(vterm_t *vt, const int *params, const bool *subparams, int count)
{
    if (count == 0) {
        vt->current_attr = VTERM_DEFAULT_ATTR;
        vt->bold = 0;
        vt->reverse = 0;
        vt->fg_standard = 1;
        return;
    }

    for (int i = 0; i < count; i++) {
        // Subparameters of attributes that aren't supported, such as the underline style of 4:3
        if (subparams[i]) {
            continue;
        }
        const int num = params[i];
        const uint8_t fg = VTERM_ATTR_FG(vt->current_attr);
        const uint8_t bg = VTERM_ATTR_BG(vt->current_attr);

        if (num >= 90 && num <= 97) {
            // Bright foreground colors (8-15)
            vt->current_attr = VTERM_ATTR((num - 90) | VTERM_BRIGHT, bg);
            vt->fg_standard = 0;
        } else if (num >= 30 && num <= 37) {
            // Standard foreground colors (0-7), bright while bold
            vt->current_attr = VTERM_ATTR((num - 30) | vt->bold, bg);
            vt->fg_standard = 1;
        } else if (num == 0) {
            vt->current_attr = VTERM_DEFAULT_ATTR;
            vt->bold = 0;
            vt->reverse = 0;
            vt->fg_standard = 1;
        } else if (num == 1) {
            // Bold shows the standard colours as their bright variant
            vt->bold = VTERM_BRIGHT;
            if (vt->fg_standard) {
                vt->current_attr = VTERM_ATTR(fg | VTERM_BRIGHT, bg);
            }
        } else if (num == 22) {
            vt->bold = 0;
            if (vt->fg_standard) {
                vt->current_attr = VTERM_ATTR(fg & 0x07, bg);
            }
        } else if (num == 7) {
            vt->reverse = 1;
        } else if (num == 27) {
            vt->reverse = 0;
        } else if (num == 38 || num == 48) {
            // Extended colours: 38;5;N (256 colours) or 38;2;R;G;B (truecolor, shown as the closest of
            // the 256 colours). The colon forms are 38:5:N, 38:2:R:G:B and 38:2:<colour space>:R:G:B.
            int colour = -1;
            if (i + 1 < count && subparams[i + 1]) {
                int last = i + 1;
                while (last + 1 < count && subparams[last + 1]) {
                    last++;
                }
                const int subparam_count = last - i;
                if (params[i + 1] == 5 && subparam_count >= 2) {
                    colour = params[i + 2];
                } else if (params[i + 1] == 2 && subparam_count >= 4) {
                    colour = rgb_to_index(params[last - 2], params[last - 1], params[last]);
                }
                i = last;
            } else if (i + 2 < count && params[i + 1] == 5) {
                colour = params[i + 2];
                i += 2;
            } else if (i + 4 < count && params[i + 1] == 2) {
                colour = rgb_to_index(params[i + 2], params[i + 3], params[i + 4]);
                i += 4;
            }
            if (colour >= 0 && colour <= 255) {
                if (num == 38) {
                    vt->current_attr = VTERM_ATTR(colour, bg);
                    vt->fg_standard = 0;
                } else {
                    vt->current_attr = VTERM_ATTR(fg, colour);
                }
            }
        } else if (num == 39) {
            // Default foreground
            vt->current_attr = VTERM_ATTR(VTERM_WHITE | vt->bold, bg);
            vt->fg_standard = 1;
        } else if (num >= 40 && num <= 47) {
            // Standard background colors (0-7)
            vt->current_attr = VTERM_ATTR(fg, num - 40);
        } else if (num == 49) {
            // Default background
            vt->current_attr = VTERM_ATTR(fg, VTERM_BLACK);
        } else if (num >= 100 && num <= 107) {
            // Bright background colors (8-15)
            vt->current_attr = VTERM_ATTR(fg, (num - 100) | VTERM_BRIGHT);
        }
    }
}

/* Sends a response to a query to the program, through the input queue of the VT */
static void vterm_reply(vterm_t *vt, const char *response)
{
    // A reply that doesn't fit is dropped, as part of one would be misread as key presses
    if (uxQueueSpacesAvailable(vt->input_queue) < strlen(response)) {
        return;
    }
    for (const char *c = response; *c != '\0'; c++) {
        vterm_send_input(vt->session, (int)(vt - vt->session->vterms), *c);
    }
}

/* Sets (h) or resets (l) DEC private modes: ESC [ ? Pm h/l */
static void vterm_set_private_modes(vterm_t *vt, const int *params, int count, int enable)
{
    for (int i = 0; i < count; i++) {
        switch (params[i]) {
        case 1:
            // DECCKM
            vt->application_cursor_keys = enable;
            break;
        case 7:
            // DECAWM
            vt->autowrap = enable;
            if (!enable) {
                vt->pending_wrap = 0;
            }
            break;
        case 25:
            // DECTCEM
            vt->cursor_visible = enable;
            break;
        case 47:
        case 1047:
            vterm_set_alternate_screen(vt, enable, 0);
            break;
        case 1049:
            // The alternate screen, with the cursor saved before showing it and restored after
            vterm_set_alternate_screen(vt, enable, 1);
            break;
        default:
            break;
        }
    }
}

/* Executes a control sequence: ESC [ <escape_buf> <final> */
static void vterm_dispatch_csi(vterm_t *vt, char final)
{
    const char *text = vt->escape_buf;
    const char prefix = (*text >= '<' && *text <= '?') ? *text : '\0';
    if (prefix != '\0') {
        text++;
    }
    // Sequences with intermediate bytes (e.g. ESC [ 2 SP q) aren't supported
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > ';') {
            return;
        }
    }

    int params[MAX_PARAMS];
    bool subparams[MAX_PARAMS];
    const int count = parse_params(text, params, subparams);

    if (final == 'c' && (prefix == '\0' || prefix == '>') && param_or(params, count, 0, 0) == 0) {
        // DA: a VT220 with ANSI colour, or for the secondary DA a VT220 with firmware version 10
        vterm_reply(vt, prefix == '>' ? "\x1b[>1;10;0c" : "\x1b[?62;22c");
        return;
    }
    if (prefix == '?') {
        if (final == 'h' || final == 'l') {
            vterm_set_private_modes(vt, params, count, final == 'h');
        }
        return;
    }
    if (prefix != '\0') {
        return;
    }

    /* Cursor movement and screen changes supersede a wrap left pending by the last character.
     * SGR changes neither, and REP prints through vterm_print(), which resolves the wrap. */
    if (final != 'm' && final != 'b') {
        vt->pending_wrap = 0;
    }

    const int rows = effective_rows(vt);
    const int cols = effective_cols(vt);
    vterm_cell_t *row = &vt->cells[vt->cursor_y * VTERM_COLS];

    switch (final) {
    case 'm':
        vterm_apply_sgr(vt, params, subparams, count);
        break;
    case 'J': {
        // ED - Erase in Display. The cursor stays where it is.
        const int mode = param_or(params, count, 0, 0);
        const int cursor = vt->cursor_y * VTERM_COLS + vt->cursor_x;
        if (mode == 0) {
            clear_cells(&vt->cells[cursor], VTERM_ROWS * VTERM_COLS - cursor, vt->current_attr);
        } else if (mode == 1) {
            clear_cells(vt->cells, cursor + 1, vt->current_attr);
        } else if (mode == 2) {
            clear_cells(vt->cells, VTERM_ROWS * VTERM_COLS, vt->current_attr);
        }
        break;
    }
    case 'H':
    case 'f': {
        // CUP - Cursor Position (1-based)
        const int y = param_or(params, count, 0, 1) - 1;
        const int x = param_or(params, count, 1, 1) - 1;
        vt->cursor_y = y < rows ? y : rows - 1;
        vt->cursor_x = x < cols ? x : cols - 1;
        break;
    }
    case 'A': {
        // CUU - Cursor Up
        vt->cursor_y -= param_or(params, count, 0, 1);
        if (vt->cursor_y < 0) vt->cursor_y = 0;
        break;
    }
    case 'B': {
        // CUD - Cursor Down
        vt->cursor_y += param_or(params, count, 0, 1);
        if (vt->cursor_y >= rows) vt->cursor_y = rows - 1;
        break;
    }
    case 'C': {
        // CUF - Cursor Forward
        vt->cursor_x += param_or(params, count, 0, 1);
        if (vt->cursor_x >= cols) vt->cursor_x = cols - 1;
        break;
    }
    case 'D': {
        // CUB - Cursor Back
        vt->cursor_x -= param_or(params, count, 0, 1);
        if (vt->cursor_x < 0) vt->cursor_x = 0;
        break;
    }
    case 'G':
    case '`': {
        // CHA/HPA - Cursor Horizontal Absolute: move to column N (1-based) on the current row
        const int x = param_or(params, count, 0, 1) - 1;
        vt->cursor_x = x < cols ? x : cols - 1;
        break;
    }
    case 'd': {
        // VPA - Vertical Position Absolute: move to row N (1-based) in the current column
        const int y = param_or(params, count, 0, 1) - 1;
        vt->cursor_y = y < rows ? y : rows - 1;
        break;
    }
    case 'K': {
        // EL - Erase in Line
        const int mode = param_or(params, count, 0, 0);
        if (mode == 0) {
            clear_cells(&row[vt->cursor_x], VTERM_COLS - vt->cursor_x, vt->current_attr);
        } else if (mode == 1) {
            clear_cells(row, vt->cursor_x + 1, vt->current_attr);
        } else if (mode == 2) {
            clear_cells(row, VTERM_COLS, vt->current_attr);
        }
        break;
    }
    case 'X': {
        // ECH - Erase N Characters
        int n = param_or(params, count, 0, 1);
        if (n > VTERM_COLS - vt->cursor_x) n = VTERM_COLS - vt->cursor_x;
        clear_cells(&row[vt->cursor_x], n, vt->current_attr);
        break;
    }
    case '@': {
        // ICH - Insert N blank Characters at the cursor, shifting the rest of the row right
        int n = param_or(params, count, 0, 1);
        if (n > cols - vt->cursor_x) n = cols - vt->cursor_x;
        memmove(&row[vt->cursor_x + n], &row[vt->cursor_x], (cols - vt->cursor_x - n) * sizeof(vterm_cell_t));
        clear_cells(&row[vt->cursor_x], n, vt->current_attr);
        break;
    }
    case 'P': {
        // DCH - Delete N Characters at the cursor, shifting the rest of the row left
        int n = param_or(params, count, 0, 1);
        if (n > cols - vt->cursor_x) n = cols - vt->cursor_x;
        memmove(&row[vt->cursor_x], &row[vt->cursor_x + n], (cols - vt->cursor_x - n) * sizeof(vterm_cell_t));
        clear_cells(&row[cols - n], n, vt->current_attr);
        break;
    }
    case 'b': {
        // REP - Repeat the last printed character N times
        if (vt->last_char != 0) {
            int n = param_or(params, count, 0, 1);
            if (n > rows * cols) n = rows * cols;
            for (int i = 0; i < n; i++) {
                vterm_print(vt, vt->last_char);
            }
        }
        break;
    }
    case 'S':
    case 'T': {
        // SU/SD - Scroll the region Up or Down N lines. The cursor stays where it is.
        int n = param_or(params, count, 0, 1);
        if (n > rows) n = rows;
        const int cursor_y = vt->cursor_y;
        for (int i = 0; i < n; i++) {
            if (final == 'S') {
                vterm_scroll_region_up(vt);
            } else {
                vterm_scroll_region_down(vt);
            }
        }
        vt->cursor_y = cursor_y;
        break;
    }
    case 'L': {
        // IL - Insert Lines: insert N blank lines at the cursor row, within the scroll region
        const int bottom = region_bottom(vt);
        if (vt->cursor_y < vt->scroll_top || vt->cursor_y >= bottom) break;
        int n = param_or(params, count, 0, 1);
        if (n > bottom - vt->cursor_y) n = bottom - vt->cursor_y;

        int lines_to_move = bottom - vt->cursor_y - n;
        if (lines_to_move > 0) {
            memmove(&vt->cells[(vt->cursor_y + n) * VTERM_COLS],
                    &vt->cells[vt->cursor_y * VTERM_COLS],
                    lines_to_move * VTERM_COLS * sizeof(vterm_cell_t));
        }
        clear_rows(vt, vt->cursor_y, vt->cursor_y + n);
        break;
    }
    case 'M': {
        // DL - Delete Lines: delete N lines at the cursor row, within the scroll region
        const int bottom = region_bottom(vt);
        if (vt->cursor_y < vt->scroll_top || vt->cursor_y >= bottom) break;
        int n = param_or(params, count, 0, 1);
        if (n > bottom - vt->cursor_y) n = bottom - vt->cursor_y;

        int lines_to_move = bottom - vt->cursor_y - n;
        if (lines_to_move > 0) {
            memmove(&vt->cells[vt->cursor_y * VTERM_COLS],
                    &vt->cells[(vt->cursor_y + n) * VTERM_COLS],
                    lines_to_move * VTERM_COLS * sizeof(vterm_cell_t));
        }
        clear_rows(vt, bottom - n, bottom);
        break;
    }
    case 'r': {
        // DECSTBM - Set Scroll Region: ESC[top;bottom r (1-based), no parameters is the whole screen
        // Each parameter falls back to its own default when omitted, e.g. ESC[;4r
        int top = param_or(params, count, 0, 1);
        int bottom = param_or(params, count, 1, rows);
        if (bottom > rows) bottom = rows;
        if (top < bottom) {
            vt->scroll_top = top - 1;
            vt->scroll_bottom = (bottom == rows) ? 0 : bottom;
        }
        vt->cursor_x = 0;
        vt->cursor_y = 0;
        break;
    }
    case 's':
        // SCOSC - Save Cursor
        if (count == 0) {
            vterm_save_cursor(vt, &vt->saved);
        }
        break;
    case 'u':
        // SCORC - Restore Cursor
        if (count == 0) {
            vterm_restore_cursor(vt, &vt->saved);
        }
        break;
    case 'n':
        /*
         * Device Status Report. ESC[6n asks where the cursor is, and the reply goes back
         * through the input queue - the same one that carries key presses, since that is the
         * only channel back to the program.
         *
         * This is how a program discovers the screen size: drive the cursor far past the edge
         * with ESC[999;999H, which clamps, then ask where it ended up. The clamp in the 'H'
         * handler above is against the real grid, so the answer is correct by construction.
         */
        if (count == 1 && params[0] == 6) {
            char resp[32];
            snprintf(resp, sizeof(resp), "\x1b[%d;%dR", vt->cursor_y + 1, vt->cursor_x + 1);
            vterm_reply(vt, resp);
        }
        break;
    default:
        break;
    }
}

/* Executes the final byte of an escape sequence: ESC <c> */
static void vterm_dispatch_esc(vterm_t *vt, char c)
{
    switch (c) {
    case 'D':
        // IND - Index: move cursor down, scroll the region if at its bottom
        vterm_line_feed(vt);
        break;
    case 'M':
        // RI - Reverse Index: move cursor up, scroll the region down if at its top
        if (vt->cursor_y == vt->scroll_top) {
            vterm_scroll_region_down(vt);
        } else if (vt->cursor_y > 0) {
            vt->cursor_y--;
        }
        break;
    case 'E':
        // NEL - Next Line: move to column 1 of next line, scroll if needed
        vt->cursor_x = 0;
        vterm_line_feed(vt);
        break;
    case '7':
        vterm_save_cursor(vt, &vt->saved);
        break;
    case '8':
        vterm_restore_cursor(vt, &vt->saved);
        break;
    case 'c':
        vterm_reset(vt);
        break;
    default:
        // Others, such as keypad modes (ESC = and ESC >), are ignored
        break;
    }
}

/*
 * Handles a byte of an escape sequence, while one is being parsed.
 * Sequences that aren't supported are consumed entirely, so their bytes don't show as text.
 */
static void vterm_handle_escape(vterm_t *vt, char c)
{
    if (vt->escape_state == ESCAPE_STRING) {
        // Ends with BEL or ST (ESC \)
        if (c == '\a') {
            vt->escape_state = ESCAPE_NONE;
        } else if (c == '\033') {
            vt->escape_state = ESCAPE_STRING_ESC;
        }
        return;
    }
    if (vt->escape_state == ESCAPE_STRING_ESC) {
        vt->escape_state = ESCAPE_NONE;
        if (c == '\\') {
            return;
        }
        // Not ST: the ESC started a new sequence
        vt->escape_state = ESCAPE_ESC;
    }

    // Control characters are executed in the middle of a sequence. CAN and SUB cancel it, and ESC starts a new one.
    if ((unsigned char)c < 0x20) {
        if (c == '\030' || c == '\032') {
            vt->escape_state = ESCAPE_NONE;
        } else if (c == '\033') {
            vt->escape_state = ESCAPE_ESC;
        } else {
            vterm_control(vt, c);
        }
        return;
    }

    switch (vt->escape_state) {
    case ESCAPE_ESC:
        if (c == '[') {
            vt->escape_state = ESCAPE_CSI;
            vt->escape_len = 0;
            vt->escape_buf[0] = '\0';
            vt->escape_overflow = 0;
        } else if (c == ']' || c == 'P' || c == '_' || c == '^' || c == 'X') {
            // OSC, DCS, APC, PM and SOS
            vt->escape_state = ESCAPE_STRING;
        } else if (c >= 0x20 && c <= 0x2F) {
            // Intermediate byte, e.g. the charset designation ESC ( B
            vt->escape_state = ESCAPE_INTERMEDIATE;
            vt->escape_buf[0] = c;
            vt->escape_len = 1;
        } else {
            vt->escape_state = ESCAPE_NONE;
            vterm_dispatch_esc(vt, c);
        }
        break;
    case ESCAPE_INTERMEDIATE:
        if (c < 0x30) {
            vt->escape_len++;
        } else {
            vt->escape_state = ESCAPE_NONE;
            // G0 and G1 designations. Sets other than line drawing are shown as ASCII.
            if (vt->escape_len == 1 && (vt->escape_buf[0] == '(' || vt->escape_buf[0] == ')')) {
                vt->charsets[vt->escape_buf[0] == ')'] = (c == '0') ? '0' : 'B';
            }
        }
        break;
    case ESCAPE_CSI:
        if (c >= 0x40 && c <= 0x7E) {
            vt->escape_state = ESCAPE_NONE;
            if (!vt->escape_overflow) {
                vterm_dispatch_csi(vt, c);
            }
        } else if (vt->escape_len < (int)sizeof(vt->escape_buf) - 1) {
            vt->escape_buf[vt->escape_len++] = c;
            vt->escape_buf[vt->escape_len] = '\0';
        } else {
            vt->escape_overflow = 1;
        }
        break;
    default:
        vt->escape_state = ESCAPE_NONE;
        break;
    }
}

/* Handles a byte that isn't printable ASCII outside of an escape sequence, or any byte inside one */
static void vterm_process_byte(vterm_t *vt, unsigned char c)
{
    if (vt->escape_state != ESCAPE_NONE) {
        vterm_handle_escape(vt, (char)c);
        return;
    }

    if (vt->utf8_remaining > 0) {
        if ((c & 0xC0) == 0x80) {
            vt->utf8_codepoint = (vt->utf8_codepoint << 6) | (c & 0x3F);
            vt->utf8_remaining--;
            if (vt->utf8_remaining == 0) {
                const uint32_t codepoint = vt->utf8_codepoint;
                // Overlong encodings and surrogates are invalid
                const int valid = codepoint >= vt->utf8_minimum && codepoint <= 0x10FFFF && (codepoint < 0xD800 || codepoint > 0xDFFF);
                vterm_print(vt, valid ? codepoint : REPLACEMENT_CHARACTER);
            }
            return;
        }
        // The sequence ended early
        vt->utf8_remaining = 0;
        vterm_print(vt, REPLACEMENT_CHARACTER);
    }

    if (c >= 0xC2 && c <= 0xDF) {
        vt->utf8_codepoint = c & 0x1F;
        vt->utf8_remaining = 1;
        vt->utf8_minimum = 0x80;
    } else if (c >= 0xE0 && c <= 0xEF) {
        vt->utf8_codepoint = c & 0x0F;
        vt->utf8_remaining = 2;
        vt->utf8_minimum = 0x800;
    } else if (c >= 0xF0 && c <= 0xF4) {
        vt->utf8_codepoint = c & 0x07;
        vt->utf8_remaining = 3;
        vt->utf8_minimum = 0x10000;
    } else if (c >= 0x80) {
        vterm_print(vt, REPLACEMENT_CHARACTER);
    } else if (c == '\033') {
        vt->escape_state = ESCAPE_ESC;
    } else if (c < 0x20) {
        vterm_control(vt, (char)c);
    } else if (c != 0x7F) {
        vterm_print(vt, c);
    }
}

// ============ Public API ============

static const uint16_t DEFAULT_PALETTE[16];

vterm_session_t *vterm_create(void)
{
    const struct MemoryPolicy state_policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };

    vterm_session_t *session = (vterm_session_t *)memory_calloc_with_policy(1, sizeof(vterm_session_t), &state_policy);
    if (session == NULL) return NULL;
    mutex_construct(&session->input_mux);
    mutex_construct(&session->input_cb_mux);
    memcpy(session->palette, DEFAULT_PALETTE, sizeof(session->palette));
    session->saved_active_vt = -1;

    // 1. Allocate the shared HOT buffer
    session->iram_buffer = (vterm_cell_t *)memory_calloc_with_policy(1, BUFFER_SIZE_BYTES, &state_policy);
    if (!session->iram_buffer) {
        printf("Failed to allocate IRAM vterm buffer\n");
        vterm_destroy(session);
        return NULL;
    }

    // 2. Allocate VTs struct
    session->vterms = (vterm_t *)memory_calloc_with_policy(VTERM_COUNT, sizeof(vterm_t), &state_policy);
    if (!session->vterms) {
        vterm_destroy(session);
        return NULL;
    }

    for (int i = 0; i < VTERM_COUNT; i++) {
        vterm_t *vt = &session->vterms[i];
        vt->session = session;
        vt->input_queue = xQueueCreate(INPUT_QUEUE_SIZE, sizeof(char));
        vt->mutex = xSemaphoreCreateMutex();
        if (vt->input_queue == NULL || vt->mutex == NULL) {
            vterm_destroy(session);
            return NULL;
        }

#if VTERM_COUNT > 1
        // Allocate PSRAM backing store for VT switching
        const struct MemoryPolicy external_policy = { .required = MEMORY_CAPABILITY_EXTERNAL, .desired = 0, .alignment = 0 };
        vt->storage_cells = (vterm_cell_t *)memory_alloc_with_policy(BUFFER_SIZE_BYTES, &external_policy);
        if (!vt->storage_cells) {
            printf("Failed to allocate PSRAM for VT %d (PSRAM required for %d VTs)\n", i, VTERM_COUNT);
            vterm_destroy(session);
            return NULL;
        }

        // Default: point to storage. Switch() will fix the active one.
        vt->cells = vt->storage_cells;
#else
        // Single VT mode: no storage needed, always uses IRAM buffer
        vt->storage_cells = NULL;
        vt->cells = session->iram_buffer;
#endif

        vterm_clear_internal(vt);
    }

    // 3. Set up initial active VT (0)
    session->active_vt = 0;
    session->dirty = true;
#if VTERM_COUNT > 1
    // Load VT0 storage into IRAM
    memcpy(session->iram_buffer, session->vterms[0].storage_cells, BUFFER_SIZE_BYTES);
    // Point VT0 to IRAM
    session->vterms[0].cells = session->iram_buffer;
#endif
    // In single VT mode, cells already points to iram_buffer

    return session;
}

void vterm_destroy(vterm_session_t *session)
{
    if (session->vterms != NULL) {
        for (int i = 0; i < VTERM_COUNT; i++) {
            vterm_t *vt = &session->vterms[i];
            if (vt->input_queue != NULL) {
                vQueueDelete(vt->input_queue);
            }
            if (vt->mutex != NULL) {
                vSemaphoreDelete(vt->mutex);
            }
#if VTERM_COUNT > 1
            if (vt->storage_cells != NULL) {
                memory_free(vt->storage_cells);
            }
#endif
            if (vt->normal_screen != NULL) {
                memory_free(vt->normal_screen);
            }
        }
        memory_free(session->vterms);
    }

    if (session->iram_buffer != NULL) {
        memory_free(session->iram_buffer);
    }

    mutex_destruct(&session->input_mux);
    mutex_destruct(&session->input_cb_mux);
    memory_free(session);
}

vterm_cell_t *vterm_get_direct_buffer(vterm_session_t *session)
{
    return session->iram_buffer;
}

void vterm_switch(vterm_session_t *session, int vt_id)
{
#if VTERM_COUNT > 1
    if (vt_id < 0 || vt_id >= VTERM_COUNT) return;
    if (vt_id == session->active_vt) return;

    vterm_t *old_vt = &session->vterms[session->active_vt];
    vterm_t *new_vt = &session->vterms[vt_id];

    // Lock both to ensure no writing happens during swap
    xSemaphoreTake(old_vt->mutex, portMAX_DELAY);
    xSemaphoreTake(new_vt->mutex, portMAX_DELAY);

    // 1. Save Active State: Copy IRAM -> Old PSRAM Storage
    memcpy(old_vt->storage_cells, session->iram_buffer, BUFFER_SIZE_BYTES);
    old_vt->cells = old_vt->storage_cells; // Old now points to PSRAM

    // 2. Load New State: Copy New PSRAM Storage -> IRAM
    memcpy(session->iram_buffer, new_vt->storage_cells, BUFFER_SIZE_BYTES);
    new_vt->cells = session->iram_buffer; // New now points to IRAM

    session->active_vt = vt_id;
    session->dirty = true;

    xSemaphoreGive(new_vt->mutex);
    xSemaphoreGive(old_vt->mutex);

    if (session->on_switch_cb) session->on_switch_cb(vt_id);
#else
    (void)vt_id; // Single VT mode: switching disabled
#endif
}

void vterm_write(vterm_session_t *session, int vt_id, const char *data, size_t len)
{
    if (vt_id < 0 || vt_id >= VTERM_COUNT) return;
    vterm_t *vt = &session->vterms[vt_id];

    xSemaphoreTake(vt->mutex, portMAX_DELAY);

    const char *p = data;
    const char *end = data + len;

    // Cache state
    int cx = vt->cursor_x;
    int cy = vt->cursor_y;
    uint16_t attr = print_attr(vt);
    int pending_wrap = vt->pending_wrap;

    const int cols = effective_cols(vt);
    vterm_cell_t *cells_base = vt->cells;
    vterm_cell_t *cursor_ptr = &cells_base[cy * VTERM_COLS + cx];
    vterm_cell_t *row_end = &cells_base[cy * VTERM_COLS + cols];

    while (p < end) {
        const unsigned char c = (unsigned char)*p++;

        // Fast path: printable ASCII characters (most common case)
        if (vt->escape_state == ESCAPE_NONE && vt->utf8_remaining == 0 && c >= 32 && c < 127 && !(c >= 0x5F && uses_line_drawing(vt))) {
            /*
             * Resolve a wrap deferred by the previous character before writing this one.
             *
             * The wrap is deferred so that filling the last column of a row does not move the
             * cursor off it - which, on the bottom row, scrolled the whole screen and forced
             * anything drawing a full-width bar to leave the corner cell blank.
             */
            if (pending_wrap) {
                pending_wrap = 0;
                cx = 0;
                vt->cursor_x = cx; vt->cursor_y = cy;
                vterm_line_feed(vt);
                cy = vt->cursor_y;
                cursor_ptr = &cells_base[cy * VTERM_COLS + cx];
                row_end = &cells_base[cy * VTERM_COLS + cols];
            }

            cursor_ptr->ch = c;
            cursor_ptr->attr = attr;
            vt->last_char = c;

            if (cursor_ptr + 1 < row_end) {
                cursor_ptr++;
                cx++;
            } else if (vt->autowrap) {
                // Last column: stay here and wrap only if another printable character arrives.
                pending_wrap = 1;
            }
            continue;
        }

        // Slow path: escape sequences, control characters and UTF-8
        vt->cursor_x = cx;
        vt->cursor_y = cy;
        vt->pending_wrap = pending_wrap;

        vterm_process_byte(vt, c);

        attr = print_attr(vt);
        pending_wrap = vt->pending_wrap;
        cx = vt->cursor_x;
        cy = vt->cursor_y;
        cursor_ptr = &cells_base[cy * VTERM_COLS + cx];
        row_end = &cells_base[cy * VTERM_COLS + cols];
    }

    vt->cursor_x = cx;
    vt->cursor_y = cy;
    vt->pending_wrap = pending_wrap;

    // Set only after the cells are final, so a reader that consumes the flag sees complete content.
    if (len > 0 && vt->cells == session->iram_buffer) {
        __atomic_store_n(&session->dirty, true, __ATOMIC_RELEASE);
    }

    xSemaphoreGive(vt->mutex);
}

void vterm_write_translated(vterm_session_t *session, const char *data, size_t size)
{
    size_t start = 0;

    for (size_t i = 0; i < size; i++) {
        if (data[i] != '\n') {
            continue;
        }
        if (i > start && data[i - 1] == '\r') {
            continue; // already-paired CRLF passes through untouched
        }
        if (i > start) {
            vterm_write(session, session->active_vt, data + start, i - start);
        }
        vterm_write(session, session->active_vt, "\r\n", 2);
        start = i + 1;
    }

    if (start < size) {
        vterm_write(session, session->active_vt, data + start, size - start);
    }
}

// Helpers
void vterm_set_switch_callback(vterm_session_t *session, void (*cb)(int)) { session->on_switch_cb = cb; }
void vterm_set_input_callback(vterm_session_t *session, void (*cb)(void *), void *context) {
    mutex_lock(&session->input_cb_mux);
    session->on_input_cb = cb;
    session->on_input_context = context;
    mutex_unlock(&session->input_cb_mux);
}
int vterm_get_active(vterm_session_t *session) { return session->active_vt; }
void vterm_set_size_override(vterm_session_t *session, int rows, int cols) {
    // Clamp to LCD size — larger terminals cause OOM on ESP32 (limited SRAM)
    if (cols > VTERM_COLS) cols = VTERM_COLS;
    if (rows > VTERM_ROWS) rows = VTERM_ROWS;
    session->size_override_rows = rows;
    session->size_override_cols = cols;
    session->size_override_task = xTaskGetCurrentTaskHandle();
}

static void limit_saved_cursor(vterm_saved_cursor_t *saved, int removed_rows) {
    saved->y = saved->y > removed_rows ? saved->y - removed_rows : 0;
}

void vterm_resize(vterm_session_t *session, int rows, int cols) {
    if (rows == session->size_override_rows && cols == session->size_override_cols) {
        return;
    }
    for (int i = 0; i < VTERM_COUNT; i++) {
        vterm_t *vt = &session->vterms[i];
        // The rows around the cursor stay in view, and the ones above them go to the history
        const int cursor_y = vt->cursor_y;
        const int removed_rows = cursor_y >= rows ? cursor_y - rows + 1 : 0;
        for (int row = 0; row < removed_rows; row++) {
            vterm_scroll(vt);
        }
        vt->cursor_y = cursor_y - removed_rows;
        limit_saved_cursor(&vt->saved, removed_rows);
        clear_rows(vt, rows, VTERM_ROWS);
        if (vt->normal_screen != NULL && vt->alternate_saved.y >= rows) {
            const int removed_normal_rows = vt->alternate_saved.y - rows + 1;
            memmove(vt->normal_screen, &vt->normal_screen[removed_normal_rows * VTERM_COLS],
                    (VTERM_ROWS - removed_normal_rows) * VTERM_COLS * sizeof(vterm_cell_t));
            clear_cells(&vt->normal_screen[(VTERM_ROWS - removed_normal_rows) * VTERM_COLS],
                        removed_normal_rows * VTERM_COLS, VTERM_DEFAULT_ATTR);
            limit_saved_cursor(&vt->alternate_saved, removed_normal_rows);
        }
        if (vt->cursor_x >= cols) {
            vt->cursor_x = cols - 1;
        }
        if (cols != session->size_override_cols) {
            vt->pending_wrap = 0;
        }
        vt->scroll_top = 0;
        vt->scroll_bottom = 0;
    }
    vterm_set_size_override(session, rows, cols);
    session->dirty = true;
}

void vterm_clear_size_override(vterm_session_t *session) {
    session->size_override_task = NULL;
}

void vterm_get_size(vterm_session_t *session, int *r, int *c) {
    if (session->size_override_task == xTaskGetCurrentTaskHandle()) {
        if (r) *r = session->size_override_rows;
        if (c) *c = session->size_override_cols;
        return;
    }
    if(r) *r=VTERM_ROWS;
    if(c) *c=VTERM_COLS;
}

void vterm_get_cursor(vterm_session_t *session, int vt_id, int *col, int *row, int *visible) {
    if (vt_id >= 0 && vt_id < VTERM_COUNT) {
        vterm_t *vt = &session->vterms[vt_id];
        if (col) *col = vt->cursor_x;
        if (row) *row = vt->cursor_y;
        if (visible) *visible = vt->cursor_visible;
    }
}

bool vterm_get_application_cursor_keys(vterm_session_t *session, int vt_id) {
    return vt_id >= 0 && vt_id < VTERM_COUNT && session->vterms[vt_id].application_cursor_keys;
}

bool vterm_take_dirty(vterm_session_t *session) {
    return __atomic_exchange_n(&session->dirty, false, __ATOMIC_ACQ_REL);
}

int vterm_getchar(vterm_session_t *session, int vt_id, int timeout_ms) {
    if (vt_id < 0 || vt_id >= VTERM_COUNT) return -1;
    char c;
    TickType_t wait = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (xQueueReceive(session->vterms[vt_id].input_queue, &c, wait) == pdTRUE) return (unsigned char)c;
    return -1;
}

void vterm_send_input(vterm_session_t *session, int vt_id, char c) {
    if (vt_id < 0 || vt_id >= VTERM_COUNT) return;
    xQueueSend(session->vterms[vt_id].input_queue, &c, 0);
    mutex_lock(&session->input_cb_mux);
    if (session->on_input_cb) session->on_input_cb(session->on_input_context);
    mutex_unlock(&session->input_cb_mux);
}

void vterm_input_flush(vterm_session_t *session, int vt_id) {
    if (vt_id < 0 || vt_id >= VTERM_COUNT) return;
    xQueueReset(session->vterms[vt_id].input_queue);
}

// Hotkey / Input logic (Compact copy for completeness)
static void flush_input_buffer(vterm_session_t *session) {
    // Prevents another task from preempting mid-flush, so all chars of an escape sequence are
    // added atomically. Task context only (never called from an ISR).
    mutex_lock(&session->input_mux);
    for (int i = 0; i < session->esc_len; i++) vterm_send_input(session, session->active_vt, session->esc_buf[i]);
    session->esc_len = 0;
    mutex_unlock(&session->input_mux);
}

// Check if buffer matches a VT switch sequence, return VT number or -1
static int match_vt_hotkey(vterm_session_t *session)
{
    if (session->esc_len < 2) return -1;
    
    // Must start with ESC
    if (session->esc_buf[0] != '\033') return -1;
    
    // ESC O <x> - F1-F4 or Ctrl+F1-F4
    if (session->esc_len >= 3 && session->esc_buf[1] == 'O') {
        char c = session->esc_buf[2];
        // ESC O P/Q/R/S = F1-F4
        if (c == 'P') return 0;
        if (c == 'Q') return 1;
        if (c == 'R') return 2;
        if (c == 'S') return 3;
        
        // ESC O 5 P/Q/R/S = Ctrl+F1-F4 (some terminals)
        if (session->esc_len >= 4 && c == '5') {
            char d = session->esc_buf[3];
            if (d == 'P') return 0;
            if (d == 'Q') return 1;
            if (d == 'R') return 2;
            if (d == 'S') return 3;
        }
    }
    
    // ESC [ ... sequences
    if (session->esc_len >= 3 && session->esc_buf[1] == '[') {
        // Null-terminate for easier parsing
        session->esc_buf[session->esc_len] = '\0';
        
        // ESC [ 1 ; 5 P/Q/R/S = Ctrl+F1-F4 (xterm)
        if (session->esc_len == 6 && session->esc_buf[2] == '1' && session->esc_buf[3] == ';' && session->esc_buf[4] == '5') {
            char c = session->esc_buf[5];
            if (c == 'P') return 0;
            if (c == 'Q') return 1;
            if (c == 'R') return 2;
            if (c == 'S') return 3;
        }
        
        // ESC [ 11~ to [14~ = F1-F4 (vt style)
        // ESC [ 11;5~ to [14;5~ = Ctrl+F1-F4 (vt style with modifier)
        if (session->esc_buf[session->esc_len - 1] == '~') {
            int num = 0;
            
            // Parse: ESC [ <num> ~ or ESC [ <num> ; <mod> ~
            char *p = &session->esc_buf[2];
            while (*p >= '0' && *p <= '9') {
                num = num * 10 + (*p - '0');
                p++;
            }
            // Skip optional modifier (;5 etc) - we accept with or without
            if (*p == ';') {
                p++;
                while (*p >= '0' && *p <= '9') p++;
            }
            
            // F1=11, F2=12, F3=13, F4=14
            if (num >= 11 && num <= 14) {
                return num - 11;
            }
        }
        
        // ESC [ 49;5u to [52;5u = Ctrl+1-4 (CSI u / fixterms)
        // 49='1', 50='2', 51='3', 52='4'
        if (session->esc_buf[session->esc_len - 1] == 'u') {
            int codepoint = 0;
            int modifier = 0;
            
            char *p = &session->esc_buf[2];
            while (*p >= '0' && *p <= '9') {
                codepoint = codepoint * 10 + (*p - '0');
                p++;
            }
            if (*p == ';') {
                p++;
                while (*p >= '0' && *p <= '9') {
                    modifier = modifier * 10 + (*p - '0');
                    p++;
                }
            }
            
            // Modifier 5 = Ctrl
            if (modifier == 5 && codepoint >= 49 && codepoint <= 52) {
                return codepoint - 49;  // '1'->0, '2'->1, etc.
            }
        }
    }
    
    return -1;
}

// Check if we're in the middle of a potential hotkey sequence
static int could_be_hotkey(vterm_session_t *session)
{
    if (session->esc_len == 0) return 0;
    if (session->esc_buf[0] != '\033') return 0;
    if (session->esc_len == 1) return 1;  // Just ESC, wait for more
    
    char c1 = session->esc_buf[1];
    
    // ESC O ... or ESC [ ... could be hotkeys
    if (c1 == 'O' || c1 == '[') {
        // Limit max length to avoid hanging on garbage
        if (session->esc_len > 10) return 0;
        
        // Check for terminal characters
        if (session->esc_len >= 3) {
            char last = session->esc_buf[session->esc_len - 1];
            // These end a sequence
            if (last == '~' || last == 'u' || 
                (last >= 'A' && last <= 'Z') ||
                (c1 == 'O' && session->esc_len >= 3 && last >= 'P' && last <= 'S')) {
                return 0;  // Sequence complete, should be matched by now
            }
        }
        return 1;  // Still building sequence
    }
    
    return 0;
}

int vterm_input_feed(vterm_session_t *session, char c)
{
    // Timeout: if we're in escape state too long, flush and reset
    if (session->esc_len > 0) {
        if ((xTaskGetTickCount() - session->esc_start) > pdMS_TO_TICKS(20)) {
            flush_input_buffer(session);
        }
    }
    
    // Start of new escape sequence?
    if (session->esc_len == 0 && c == '\033') {
        session->esc_buf[session->esc_len++] = c;
        session->esc_start = xTaskGetTickCount();
        return 0;  // Buffering
    }
    
    // If we're in an escape sequence, add to buffer
    if (session->esc_len > 0) {
        if (session->esc_len < (int)sizeof(session->esc_buf) - 1) {
            session->esc_buf[session->esc_len++] = c;
        }
        
        // Check for complete hotkey match
        int vt = match_vt_hotkey(session);
        if (vt >= 0) {
            session->esc_len = 0;
            vterm_switch(session, vt);
            return 1;  // Hotkey handled
        }
        
        // Could this still become a hotkey?
        if (could_be_hotkey(session)) {
            return 0;  // Keep buffering
        }
        
        // Not a hotkey, flush as regular input
        flush_input_buffer(session);
        return 0;
    }
    
    // Normal character, pass through
    vterm_send_input(session, session->active_vt, c);
    return 0;
}

// ============ Palette API ============

/*
 * Default 16-colour palette (RGB565).
 *
 * The dark half is a little brighter than xterm's, which is what the renderer used before it read
 * this table rather than keeping its own copy. Those values are kept here so the terminal looks the
 * same as it always has; xterm's darker set is legible on a monitor but muddy on this display.
 */
static const uint16_t DEFAULT_PALETTE[16] = {
    0x0000,  // 0: Black
    0xA000,  // 1: Red (dark)
    0x0540,  // 2: Green (dark)
    0xA540,  // 3: Yellow (dark/brown)
    0x0015,  // 4: Blue (dark)
    0xA015,  // 5: Magenta (dark)
    0x0555,  // 6: Cyan (dark)
    0xAD55,  // 7: White (light gray)
    0x52AA,  // 8: Bright Black (dark gray)
    0xF800,  // 9: Bright Red
    0x07E0,  // 10: Bright Green
    0xFFE0,  // 11: Bright Yellow
    0x001F,  // 12: Bright Blue
    0xF81F,  // 13: Bright Magenta
    0x07FF,  // 14: Bright Cyan
    0xFFFF   // 15: Bright White
};

void vterm_set_palette(vterm_session_t *session, const uint16_t palette[16])
{
    for (int i = 0; i < 16; i++) {
        session->palette[i] = palette[i];
    }
}

const uint16_t *vterm_get_palette(vterm_session_t *session)
{
    return session->palette;
}

uint16_t vterm_palette_colour(vterm_session_t *session, uint8_t index)
{
    if (index < 16) {
        return session->palette[index];
    }
    int r, g, b;
    if (index < 232) {
        const int cube = index - 16;
        r = CUBE_LEVELS[cube / 36];
        g = CUBE_LEVELS[(cube / 6) % 6];
        b = CUBE_LEVELS[cube % 6];
    } else {
        r = g = b = 8 + 10 * (index - 232);
    }
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

// ============ Graphics Mode Integration ============

int vterm_enter_graphics_mode(vterm_session_t *session)
{
    if (session->graphics_mode_active) {
        return 0;  // Already in graphics mode
    }

    // Save current active VT index
    session->saved_active_vt = session->active_vt;

#if VTERM_COUNT > 1
    // Save active VT's IRAM buffer to its PSRAM storage
    vterm_t *active = &session->vterms[session->active_vt];
    xSemaphoreTake(active->mutex, portMAX_DELAY);
    memcpy(active->storage_cells, session->iram_buffer, BUFFER_SIZE_BYTES);
    xSemaphoreGive(active->mutex);
#endif
    // In single VT mode, IRAM buffer stays in place (no storage to save to)

    session->graphics_mode_active = 1;
    return 0;
}

int vterm_exit_graphics_mode(vterm_session_t *session)
{
    if (!session->graphics_mode_active) {
        return 0;  // Not in graphics mode
    }

#if VTERM_COUNT > 1
    // Restore saved VT state from PSRAM to IRAM
    if (session->saved_active_vt >= 0 && session->saved_active_vt < VTERM_COUNT) {
        vterm_t *vt = &session->vterms[session->saved_active_vt];
        xSemaphoreTake(vt->mutex, portMAX_DELAY);
        memcpy(session->iram_buffer, vt->storage_cells, BUFFER_SIZE_BYTES);
        vt->cells = session->iram_buffer;
        xSemaphoreGive(vt->mutex);

        session->active_vt = session->saved_active_vt;
    }
#endif
    // In single VT mode, IRAM buffer is already in place (never moved)

    session->graphics_mode_active = 0;
    session->saved_active_vt = -1;
    return 0;
}