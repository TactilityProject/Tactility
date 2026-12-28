#pragma once

#include <cstddef>
#include <cstdio>
#include <vector>

/** Shows text one screen at a time, like the `more` command. Going back needs an input that can seek. */
class Pager {
public:
    /** @return the next key, or a negative number when there are no more keys */
    using ReadKey = int (*)(void* context);

    /** @param[in] rows height of the terminal, at least 2 */
    Pager(int columns, int rows, ReadKey readKey, void* context) : columns(columns), textRows(rows - 1), readKey(readKey), context(context) {}

    /** @return false when the user quit */
    bool show(FILE* input);

private:
    /** One character with all its bytes, or an escape sequence */
    struct Symbol {
        char bytes[32];
        size_t length = 0;
        int width = 1;

        void add(int byte);
        /** @return false at the end of the input */
        bool read(FILE* input);
    };

    enum class Action { NextPage, HalfPage, NextRow, PreviousRow, FirstPage, LastPage, Help, Quit };

    /** @return false at the end of the input */
    bool peek();
    /** Continues at an offset of the input, at the start of a row */
    void seek(long position);
    /** @return false when the input ended before the row did */
    bool readRow(bool print);
    /** @return the offset of the first row on the screen */
    long getTopOffset() const;
    /** @param[in] position the start of a row that isn't the first one */
    long findPreviousRow(long position);
    void redraw(long position);

    Action readAction();
    Action prompt(const char* text);

    int columns;
    /** The last row of the screen is for the prompt */
    int textRows;
    ReadKey readKey;
    void* context;
    /** Text rows that are used since the last prompt, also by the previous input */
    int row = 0;
    int column = 0;

    FILE* input = nullptr;
    /** Where the input starts, or negative when it can't seek */
    long start = 0;
    /** The offset of the next symbol */
    long offset = 0;
    Symbol next;
    bool hasNext = false;
    /** The offsets of the last rows, as a ring that is as long as the screen */
    std::vector<long> rowStarts;
    size_t rowCount = 0;
};
