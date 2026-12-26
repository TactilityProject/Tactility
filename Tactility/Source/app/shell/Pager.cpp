#include <Tactility/app/shell/Pager.h>
#include <Tactility/app/shell/Run.h>
#include <Tactility/app/shell/ShellBridge.h>

#include <app/io.h>

#include <tactility/filesystem/fs.h>
#include <tactility/paths.h>

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <unistd.h>

#include <Tactility/app/shell/shell/sh_stdio.h>

namespace {

constexpr int ESCAPE = 0x1B;
constexpr int CTRL_C = 0x03;
constexpr int CTRL_D = 0x04;
constexpr int CTRL_F = 0x06;
constexpr int TAB_SIZE = 8;

/** Chinese, Japanese and Korean characters and emoji take two columns */
bool isWide(uint32_t character) {
    return (character >= 0x1100 && character <= 0x115F) || (character >= 0x2E80 && character <= 0xA4CF) ||
        (character >= 0xAC00 && character <= 0xD7A3) || (character >= 0xF900 && character <= 0xFAFF) ||
        (character >= 0xFE30 && character <= 0xFE6F) || (character >= 0xFF00 && character <= 0xFF60) ||
        (character >= 0xFFE0 && character <= 0xFFE6) || character >= 0x1F300;
}

int readTerminalKey(void*) {
    int key = takeUnreadKey();
    if (key < 0) {
        unsigned char character;
        key = read(STDIN_FILENO, &character, 1) == 1 ? character : -1;
    }
    if (key == CTRL_C) {
        interruptScript(SIGINT);
    }
    return key;
}

/** @return false when reading or writing failed */
bool copy(FILE* input) {
    char buffer[256];
    size_t length;
    while ((length = fread(buffer, 1, sizeof(buffer), input)) > 0) {
        if (fwrite(buffer, 1, length, stdout) != length) {
            return false;
        }
    }
    return ferror(input) == 0 && fflush(stdout) == 0;
}

constexpr auto* HELP =
    "Space f ^F PgDn  next page\n"
    "d ^D             half a page\n"
    "Enter j Down     next line\n"
    "k Up             previous line\n"
    "g                first page\n"
    "G                last page\n"
    "h ?              this help\n"
    "q ^C             quit\n";

} // namespace

void Pager::Symbol::add(int byte) {
    if (length < sizeof(bytes)) {
        bytes[length++] = static_cast<char>(byte);
    }
}

bool Pager::Symbol::read(FILE* input) {
    int byte = fgetc(input);
    if (byte == EOF) {
        return false;
    }
    add(byte);
    if (byte == ESCAPE) {
        width = 0;
        byte = fgetc(input);
        if (byte != '[') {
            ungetc(byte, input);
            return true;
        }
        add(byte);
        // A sequence that doesn't fit isn't one
        while (length < sizeof(bytes) && (byte = fgetc(input)) != EOF) {
            add(byte);
            if (byte >= '@' && byte <= '~') {
                break;
            }
        }
        return true;
    }
    const int extraBytes = byte >= 0xF0 ? 3 : (byte >= 0xE0 ? 2 : (byte >= 0xC0 ? 1 : 0));
    uint32_t character = extraBytes == 0 ? static_cast<uint32_t>(byte) : static_cast<uint32_t>(byte) & (0x3Fu >> extraBytes);
    for (int i = 0; i < extraBytes; i++) {
        byte = fgetc(input);
        if ((byte & 0xC0) != 0x80 || byte == EOF) {
            ungetc(byte, input);
            return true;
        }
        add(byte);
        character = (character << 6) | (static_cast<uint32_t>(byte) & 0x3F);
    }
    if (character < 0x20) {
        width = 0;
    } else if (isWide(character)) {
        width = 2;
    }
    return true;
}

bool Pager::peek() {
    if (!hasNext) {
        next = {};
        hasNext = next.read(input);
    }
    return hasNext;
}

void Pager::seek(long position) {
    fseek(input, position, SEEK_SET);
    offset = position;
    hasNext = false;
    column = 0;
}

bool Pager::readRow(bool print) {
    if (peek()) {
        rowStarts[rowCount++ % rowStarts.size()] = offset;
    }
    while (peek()) {
        const char first = next.bytes[0];
        if (first == '\t') {
            column = std::min((column / TAB_SIZE + 1) * TAB_SIZE, columns);
        } else if (first == '\r') {
            column = 0;
        } else if (column + next.width > columns) {
            column = 0;
            return true;
        }
        column += next.width;
        if (print) {
            fwrite(next.bytes, 1, next.length, stdout);
        }
        offset += static_cast<long>(next.length);
        hasNext = false;
        if (first == '\n') {
            column = 0;
            return true;
        }
    }
    return false;
}

long Pager::getTopOffset() const {
    if (rowCount == 0) {
        return start;
    }
    return rowStarts[rowCount < rowStarts.size() ? 0 : rowCount % rowStarts.size()];
}
long Pager::findPreviousRow(long position) {
    // Rows are counted from the start of their line. The byte before the position can be the end of that line.
    long lineStart = start;
    char buffer[128];
    for (long end = position - 1; end > start && lineStart == start;) {
        const long size = std::min<long>(sizeof(buffer), end - start);
        end -= size;
        fseek(input, end, SEEK_SET);
        const size_t length = fread(buffer, 1, static_cast<size_t>(size), input);
        for (size_t i = length; i > 0; i--) {
            if (buffer[i - 1] == '\n') {
                lineStart = end + static_cast<long>(i);
                break;
            }
        }
    }
    seek(lineStart);
    long rowStart = lineStart;
    while (offset < position) {
        rowStart = offset;
        if (!readRow(false)) {
            break;
        }
    }
    return rowStart;
}

void Pager::redraw(long position) {
    seek(position);
    row = 0;
    rowCount = 0;
    fputs("\x1B[H\x1B[J", stdout);
}

Pager::Action Pager::readAction() {
    while (true) {
        int key = readKey(context);
        if (key == ESCAPE) {
            key = readKey(context);
            if (key == '[' || key == 'O') {
                int parameter = 0;
                key = readKey(context);
                while (key >= '0' && key <= '?') {
                    parameter = key;
                    key = readKey(context);
                }
                switch (key) {
                    case 'A': return Action::PreviousRow;
                    case 'B': return Action::NextRow;
                    case '~':
                        if (parameter == '6') {
                            return Action::NextPage;
                        }
                        continue;
                    default:
                        if (key >= 0) {
                            continue;
                        }
                }
            }
        }
        switch (key) {
            case ' ': case 'f': case CTRL_F: return Action::NextPage;
            case 'd': case CTRL_D: return Action::HalfPage;
            case '\r': case '\n': case 'j': return Action::NextRow;
            case 'k': return Action::PreviousRow;
            case 'g': return Action::FirstPage;
            case 'G': return Action::LastPage;
            case 'h': case '?': return Action::Help;
            case 'q': case 'Q': case CTRL_C: return Action::Quit;
            default:
                if (key < 0) {
                    return Action::Quit;
                }
        }
    }
}

Pager::Action Pager::prompt(const char* text) {
    fprintf(stdout, "\x1B[7m%s\x1B[0m", text);
    fflush(stdout);
    const Action action = readAction();
    fputs("\r\x1B[K", stdout);
    return action;
}

bool Pager::show(FILE* newInput) {
    input = newInput;
    start = ftell(input);
    offset = start;
    hasNext = false;
    rowStarts.resize(textRows);
    rowCount = 0;
    const bool canSeek = start >= 0;
    // After going back or to the end, the end waits for a key too. Otherwise the last page ends the pager.
    bool waitAtEnd = false;
    while (true) {
        const bool atEnd = !peek();
        if (atEnd && !waitAtEnd) {
            fflush(stdout);
            return true;
        }
        if (!atEnd && row < textRows) {
            if (readRow(true)) {
                row++;
            }
            continue;
        }
        if (column > 0) {
            fputc('\n', stdout);
            column = 0;
            row++;
        }
        const Action action = prompt(atEnd ? "--End--" : "--More--");
        switch (action) {
            case Action::NextPage:
            case Action::HalfPage:
            case Action::NextRow:
                if (atEnd) {
                    return true;
                }
                row = action == Action::NextPage ? 0 : textRows - (action == Action::HalfPage ? std::max(textRows / 2, 1) : 1);
                break;
            case Action::PreviousRow:
                if (canSeek && getTopOffset() > start) {
                    redraw(findPreviousRow(getTopOffset()));
                    waitAtEnd = true;
                }
                break;
            case Action::FirstPage:
                if (canSeek) {
                    redraw(start);
                    waitAtEnd = true;
                }
                break;
            case Action::LastPage:
                if (canSeek) {
                    while (peek()) {
                        readRow(false);
                    }
                    redraw(getTopOffset());
                    waitAtEnd = true;
                }
                break;
            case Action::Help:
                fputs(HELP, stdout);
                break;
            case Action::Quit:
                fflush(stdout);
                return false;
        }
    }
}

/** Whether the stdin of the shell itself is a file or a pipe. The shell that started this one tells that right after the start. */
static bool isShellInputData() {
    app_io_await(STDIN_FILENO, APP_FILE_WAIT_READABLE, pdMS_TO_TICKS(1000));
    return isOwnInputData();
}

extern "C" int shell_bridge_more(int argc, char** argv) {
    AppWindowSize size {};
    const bool hasKeys = app_io_ioctl(STDIN_FILENO, APP_IOCTL_GET_WINDOW_SIZE, &size) == ERROR_NONE;
    // A file or a pipe has no window size, but a terminal can lack one too
    if (argc < 2 && sh_stream_fd(STDIN_FILENO) == STDIN_FILENO && (hasKeys || !isShellInputData())) {
        fputs("usage: more [file...]\n", stderr);
        return 1;
    }

    // Both the output and the keys have to be those of a terminal
    const int outputFd = sh_stream_fd(STDOUT_FILENO);
    const bool isTerminal = hasKeys && outputFd >= 0 &&
        app_io_ioctl(outputFd, APP_IOCTL_GET_WINDOW_SIZE, &size) == ERROR_NONE && size.rows >= 2 && size.columns >= 2;
    Pager pager(size.columns, size.rows, readTerminalKey, nullptr);

    if (argc < 2) {
        if (isTerminal) {
            pager.show(stdin);
            return ferror(stdin) == 0 ? 0 : 1;
        }
        return copy(stdin) ? 0 : 1;
    }

    int status = 0;
    for (int i = 1; i < argc; i++) {
        char path[FILE_MAX_PATH_STRING_LENGTH];
        FILE* file = nullptr;
        if (shell_bridge_resolve(argv[i], path, sizeof(path)) == 0 && !directory_exists(path)) {
            file = fopen(path, "rb");
        }
        if (file == nullptr) {
            fprintf(stderr, "more: %s: cannot open\n", argv[i]);
            status = 1;
            continue;
        }
        bool isQuit = false;
        if (isTerminal) {
            isQuit = !pager.show(file);
            if (ferror(file) != 0) {
                status = 1;
            }
        } else if (!copy(file)) {
            status = 1;
        }
        fclose(file);
        if (isQuit) {
            break;
        }
    }
    return status;
}
