#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

// VT count based on memory availability
#ifdef CONFIG_SPIRAM
#define VTERM_COUNT     4   // Multiple VTs with PSRAM backing
#else
#define VTERM_COUNT     1   // Single VT for systems without PSRAM
#endif

/* Grid dimensions are configurable via Kconfig (CONFIG_VTERM_COLS/ROWS).
 * Defaults preserve the original 128x37 for existing boards (e.g. the S3 demo). */
#ifdef CONFIG_VTERM_COLS
#define VTERM_COLS      CONFIG_VTERM_COLS
#else
#define VTERM_COLS      128
#endif

#ifdef CONFIG_VTERM_ROWS
#define VTERM_ROWS      CONFIG_VTERM_ROWS
#else
#define VTERM_ROWS      37
#endif

#define VTERM_BLACK     0
#define VTERM_RED       1
#define VTERM_GREEN     2
#define VTERM_YELLOW    3
#define VTERM_BLUE      4
#define VTERM_MAGENTA   5
#define VTERM_CYAN      6
#define VTERM_WHITE     7
#define VTERM_BRIGHT    8

// Attribute packing: (bg << 8) | fg, each a colour index of the 256 colour palette
#define VTERM_ATTR(fg, bg)    ((uint16_t)((((bg) & 0xFF) << 8) | ((fg) & 0xFF)))
#define VTERM_ATTR_FG(attr)   ((uint8_t)((attr) & 0xFF))
#define VTERM_ATTR_BG(attr)   ((uint8_t)(((attr) >> 8) & 0xFF))
#define VTERM_DEFAULT_ATTR    VTERM_ATTR(VTERM_WHITE, VTERM_BLACK)

// 4-byte cell. Characters outside the Basic Multilingual Plane are stored as U+FFFD (ADR 0022).
typedef struct {
    uint16_t ch;    // Unicode codepoint
    uint16_t attr;  // Foreground and background colour index, see VTERM_ATTR()
} vterm_cell_t;

// A set of VTs with its own input, palette and callbacks. Every terminal has one.
typedef struct vterm_session vterm_session_t;

// Returns NULL when out of memory
vterm_session_t *vterm_create(void);
// Nothing may use the session anymore
void vterm_destroy(vterm_session_t *session);
void vterm_switch(vterm_session_t *session, int vt_id);
int vterm_get_active(vterm_session_t *session);
int vterm_input_feed(vterm_session_t *session, char c);
// Writes UTF-8 text and escape sequences to a VT. A character or sequence may be split across calls.
void vterm_write(vterm_session_t *session, int vt_id, const char *data, size_t len);
int vterm_getchar(vterm_session_t *session, int vt_id, int timeout_ms);
void vterm_send_input(vterm_session_t *session, int vt_id, char c);
void vterm_get_size(vterm_session_t *session, int *rows, int *cols);
void vterm_set_size_override(vterm_session_t *session, int rows, int cols);
// Changes the size of a session that has a size override. Call it on the task that writes to the session. The size must be within VTERM_ROWS and VTERM_COLS.
void vterm_resize(vterm_session_t *session, int rows, int cols);
void vterm_clear_size_override(vterm_session_t *session);
void vterm_get_cursor(vterm_session_t *session, int vt_id, int *col, int *row, int *visible);
// True while the program asked for application cursor keys (DECCKM): arrow, Home and End keys then send ESC O instead of ESC [.
bool vterm_get_application_cursor_keys(vterm_session_t *session, int vt_id);

// True if the active VT's cells or cursor changed since the last call to this function (any
// vterm_write() into it, or a vterm_switch() that made it active) - consumes (clears) the flag.
// A renderer's own blink-timer-driven cursor toggle is not tracked here; that stays its own
// responsibility, since it happens without vterm ever being written to.
bool vterm_take_dirty(vterm_session_t *session);
void vterm_set_switch_callback(vterm_session_t *session, void (*cb)(int new_vt));

// Tactility addition: called after each byte is queued by vterm_send_input(), so a reader can wait
// on its own event source instead of polling vterm_getchar(). Pass NULL to remove. Returns only
// once a callback already in progress has finished, so the previous context may be released after.
void vterm_set_input_callback(vterm_session_t *session, void (*cb)(void *context), void *context);

// Tactility addition: called just before a line scrolls off the top, while it is still readable
// via vterm_get_direct_buffer(). Lets a caller keep scrollback history that vterm itself does not.
// Pass NULL to remove.
void vterm_set_scroll_callback(vterm_session_t *session, void (*callback)(void *context), void *context);

// Zero-copy cell buffer (active VT, IRAM-backed)
vterm_cell_t *vterm_get_direct_buffer(vterm_session_t *session);

// Palette API - configurable 16-color palette (RGB565)
void vterm_set_palette(vterm_session_t *session, const uint16_t palette[16]);
const uint16_t *vterm_get_palette(vterm_session_t *session);

// The RGB565 colour of an index of the 256 colour palette: 0-15 from the configurable palette,
// 16-231 the 6x6x6 colour cube and 232-255 the greys, as in xterm.
uint16_t vterm_palette_colour(vterm_session_t *session, uint8_t index);

// Flush all pending characters from a VT's input queue.
// Call after exiting apps that used polling input (games, etc.)
void vterm_input_flush(vterm_session_t *session, int vt_id);

// Writes text to the active VT, translating LF to CRLF: the terminal needs an explicit carriage
// return to get back to column zero, but a caller that emits plain "\n" (like any other program)
// should not have to know that. The shell app pipes its own and any loaded binary's stdout/stderr
// here (see its runElf()).
void vterm_write_translated(vterm_session_t *session, const char* data, size_t size);

// Graphics mode integration
// Save current VT text buffer to PSRAM before entering graphics mode
int vterm_enter_graphics_mode(vterm_session_t *session);
// Restore VT text buffer from PSRAM after exiting graphics mode
int vterm_exit_graphics_mode(vterm_session_t *session);
