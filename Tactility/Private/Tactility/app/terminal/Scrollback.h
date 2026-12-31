#pragma once

#include <cstddef>
#include <cstdint>

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

/**
 * Scrollback history for the terminal.
 *
 * vterm keeps only what is on screen: when a line scrolls off the top it is discarded, so long
 * output cannot be reviewed. This captures those lines in a ring buffer and can paint them over the
 * live screen while the user scrolls back.
 *
 * The lines are stored as vterm cells so that colour is preserved, and the buffer lives in PSRAM -
 * a few hundred lines of an 80-column terminal is far too much for internal RAM.
 */
class Scrollback {
public:
    explicit Scrollback(vterm_session_t* session) : session(session) {}
    ~Scrollback() { end(); }
    Scrollback(const Scrollback&) = delete;
    Scrollback& operator=(const Scrollback&) = delete;

    /** Allocates the history buffer. Returns false if it could not be allocated. */
    bool begin(int columns, int lineCount);

    /** Releases the history buffer. */
    void end();

    /**
     * Captures the top line of the terminal, which is about to be scrolled away.
     *
     * Must be called immediately before vterm scrolls, while that line is still present.
     */
    void captureTopLine();

    /** Number of lines currently held. */
    int storedLines() const;

    /** How far back the view is scrolled, in lines. Zero means the live screen. */
    int offset() const;

    /**
     * Moves the view. Positive scrolls back into history, negative returns towards the present.
     * Clamped to the available history.
     * @return true if the offset changed, so the caller knows to redraw
     */
    bool scroll(int lines);

    /** Returns to the live screen. Returns true if the view moved. */
    bool reset();

    /**
     * Fills `out` with the row that should appear at screen row `screenRow` given the current offset.
     * Screen row -1 is the line above the view.
     *
     * @param[out] out receives VTERM_COLS cells
     * @return false when that row comes from the live terminal: its row screenRow - offset()
     */
    bool rowForDisplay(int screenRow, int screenRows, void* out) const;

private:
    /** Returns the stored line `age` lines back from the most recent, or null if out of range. */
    const vterm_cell_t* storedLine(int age) const;

    vterm_session_t* session;

    vterm_cell_t* buffer = nullptr;
    int bufferColumns = 0;
    int bufferLines = 0;

    // Ring buffer: `head` is where the next captured line goes, `count` how many are valid.
    int head = 0;
    int count = 0;

    // How far back the view is scrolled. 0 = live screen.
    int viewOffset = 0;
};
