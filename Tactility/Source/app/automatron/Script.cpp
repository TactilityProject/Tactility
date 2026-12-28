// SPDX-License-Identifier: GPL-3.0-or-later
#include <Tactility/TactilityConfig.h>

#if TT_FEATURE_AUTOMATRON_ENABLED

#include <Tactility/app/automatron/Script.h>

#include <Tactility/app/automatron/Actions.h>
#include <Tactility/app/automatron/Escape.h>

#include <tactility/drivers/keyboard.h>
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace tt::app::automatron {

namespace {

constexpr size_t MAX_ARGUMENTS = 16;
constexpr size_t DESCRIPTION_SIZE = 256;

struct Token {
    /** Text with quotes removed and escapes resolved */
    std::string value;
    /** Text as written, for selectors. Without the quotes when single-quoted. */
    std::string raw;
};

using Tokens = std::vector<Token>;

class Tokenizer {
    const char* text;
    size_t position = 0;
    uint32_t line = 1;

    bool isSpace(char c) const { return c == ' ' || c == '\t' || c == '\r'; }

    void skipComment() {
        while (text[position] != '\0' && text[position] != '\n') {
            position++;
        }
    }

    /** @return false when the closing quote is missing */
    bool doubleQuoted(Token& token) {
        token.raw += text[position++];
        while (text[position] != '\0' && text[position] != '"') {
            if (text[position] == '\\' && text[position + 1] != '\0') {
                if (text[position + 1] == '\n') {
                    line++;
                }
                const size_t end = appendEscape(text, position, token.value);
                token.raw.append(text + position, end - position);
                position = end;
                continue;
            }
            if (text[position] == '\n') {
                line++;
            }
            token.raw += text[position];
            token.value += text[position];
            position++;
        }
        if (text[position] != '"') {
            return false;
        }
        token.raw += text[position++];
        return true;
    }

public:
    explicit Tokenizer(const char* text) : text(text) {}

    /** Set when next() stopped at a quote without its closing quote */
    bool unterminated = false;

    /**
     * Reads the tokens of the next command.
     * @param commandLine the line on which the command starts
     * @return false at the end of the script, or at an error
     */
    bool next(Tokens& tokens, uint32_t& commandLine) {
        tokens.clear();
        while (true) {
            while (isSpace(text[position])) {
                position++;
            }
            const char c = text[position];
            if (c == '\0') {
                return !tokens.empty();
            }
            if (c == '\n' || c == ';') {
                position++;
                if (c == '\n') {
                    line++;
                }
                if (!tokens.empty()) {
                    return true;
                }
                continue;
            }
            if (c == '#') {
                skipComment();
                continue;
            }
            if (tokens.empty()) {
                commandLine = line;
            }
            Token token;
            if (c == '\'') {
                position++;
                while (text[position] != '\0' && text[position] != '\'' && text[position] != '\n') {
                    token.raw += text[position++];
                }
                if (text[position] != '\'') {
                    unterminated = true;
                    return false;
                }
                position++;
                token.value = token.raw;
            } else if (c == '"') {
                if (!doubleQuoted(token)) {
                    unterminated = true;
                    return false;
                }
            } else {
                // Quoted parts inside a word belong to it, e.g. button[text="Save as"]
                while (text[position] != '\0' && !isSpace(text[position]) && text[position] != '\n' && text[position] != ';') {
                    if (text[position] == '"') {
                        Token part;
                        if (!doubleQuoted(part)) {
                            unterminated = true;
                            return false;
                        }
                        token.raw += part.raw;
                        token.value += part.value;
                    } else {
                        token.raw += text[position];
                        token.value += text[position];
                        position++;
                    }
                }
            }
            tokens.push_back(::std::move(token));
        }
    }
};

class Interpreter {
    Session* session;
    const char* source;
    uint32_t line = 0;
    char description[DESCRIPTION_SIZE] {};

    error_t fail(error_t error, const char* format, ...) __attribute__((format(printf, 3, 4))) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(session->lastError, sizeof(session->lastError), format, arguments);
        va_end(arguments);
        return error;
    }

    error_t usage(const char* syntax) {
        return fail(ERROR_INVALID_ARGUMENT, "usage: %s", syntax);
    }

    bool number(const Token& token, int32_t& out) {
        char* end = nullptr;
        errno = 0;
        const long value = strtol(token.value.c_str(), &end, 10);
        if (token.value.empty() || *end != '\0' || errno == ERANGE || value < INT32_MIN || value > INT32_MAX) {
            return false;
        }
        out = static_cast<int32_t>(value);
        return true;
    }

    /** Optional number argument at @a index */
    bool optionalNumber(const Tokens& tokens, size_t index, int32_t& out) {
        return index >= tokens.size() || number(tokens[index], out);
    }

    /** Optional duration argument at @a index, 0 or more */
    bool optionalDuration(const Tokens& tokens, size_t index, int32_t& out) {
        return optionalNumber(tokens, index, out) && out >= 0;
    }

    static bool keyCode(const char* name, uint32_t& out) {
        static constexpr struct {
            const char* name;
            uint32_t code;
        } keys[] = {
            { "enter", CODEPOINT_ENTER },
            { "esc", CODEPOINT_ESCAPE },
            { "escape", CODEPOINT_ESCAPE },
            { "tab", CODEPOINT_TAB },
            { "backspace", CODEPOINT_BACKSPACE },
            { "delete", CODEPOINT_DELETE },
            { "left", CODEPOINT_ARROW_LEFT },
            { "up", CODEPOINT_ARROW_UP },
            { "right", CODEPOINT_ARROW_RIGHT },
            { "down", CODEPOINT_ARROW_DOWN },
            { "home", CODEPOINT_HOME },
            { "end", CODEPOINT_END },
            { "next", CODEPOINT_FOCUS_NEXT },
            { "previous", CODEPOINT_FOCUS_PREVIOUS },
            { "space", ' ' },
        };
        for (const auto& key : keys) {
            if (strcmp(name, key.name) == 0) {
                out = key.code;
                return true;
            }
        }
        // A single ASCII character
        if (name[0] != '\0' && name[1] == '\0') {
            out = static_cast<uint8_t>(name[0]);
            return true;
        }
        return false;
    }

    void describe(const char* format, ...) __attribute__((format(printf, 2, 3))) {
        int length = snprintf(description, sizeof(description), "%s:%u: ", source, static_cast<unsigned>(line));
        if (length < 0) {
            length = 0;
        } else if (static_cast<size_t>(length) >= sizeof(description)) {
            return;
        }
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(description + length, sizeof(description) - length, format, arguments);
        va_end(arguments);
    }

    error_t commandCheck(const Tokens& tokens) {
        if (tokens.size() < 3) {
            return usage("check exists|missing|checked|unchecked|text|count|app|running|stopped ...");
        }
        const char* kind = tokens[1].value.c_str();
        const char* selector = tokens[2].raw.c_str();
        ObjectInfo info;

        if (strcmp(kind, "exists") == 0 || strcmp(kind, "missing") == 0) {
            size_t count = 0;
            const error_t error = actionCount(session, selector, &count);
            if (error != ERROR_NONE) {
                return error;
            }
            const bool exists = strcmp(kind, "exists") == 0;
            describe("check %s %s (found %u)", kind, selector, static_cast<unsigned>(count));
            actionCheck(session, (count > 0) == exists, description);
        } else if (strcmp(kind, "count") == 0) {
            int32_t expected = 0;
            if (tokens.size() != 4 || !number(tokens[3], expected)) {
                return usage("check count <selector> <number>");
            }
            size_t count = 0;
            const error_t error = actionCount(session, selector, &count);
            if (error != ERROR_NONE) {
                return error;
            }
            describe("check count %s %d (found %u)", selector, static_cast<int>(expected), static_cast<unsigned>(count));
            actionCheck(session, count == static_cast<size_t>(expected), description);
        } else if (strcmp(kind, "checked") == 0 || strcmp(kind, "unchecked") == 0) {
            const error_t error = actionFind(session, selector, &info);
            if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
                return error;
            }
            const bool wanted = strcmp(kind, "checked") == 0;
            describe("check %s %s (%s)", kind, selector, error != ERROR_NONE ? "not found" : (info.checked ? "checked" : "unchecked"));
            actionCheck(session, error == ERROR_NONE && info.checked == wanted, description);
        } else if (strcmp(kind, "text") == 0) {
            if (tokens.size() != 4) {
                return usage("check text <selector> \"expected\"");
            }
            const char* expected = tokens[3].value.c_str();
            bool equal = false;
            const error_t error = actionFindText(session, selector, expected, &info, &equal);
            if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
                return error;
            }
            if (error != ERROR_NONE) {
                describe("check text %s \"%s\" (not found)", selector, expected);
            } else {
                describe("check text %s \"%s\" (was \"%s\")", selector, expected, info.text);
            }
            actionCheck(session, error == ERROR_NONE && equal, description);
        } else if (strcmp(kind, "app") == 0) {
            describe("check app %s", tokens[2].value.c_str());
            actionCheck(session, actionIsAppShown(session, tokens[2].value.c_str()), description);
        } else if (strcmp(kind, "running") == 0 || strcmp(kind, "stopped") == 0) {
            describe("check %s %s", kind, tokens[2].value.c_str());
            actionCheck(session, actionIsAppRunning(tokens[2].value.c_str()) == (strcmp(kind, "running") == 0), description);
        } else {
            return fail(ERROR_INVALID_ARGUMENT, "unknown check '%s'", kind);
        }
        return ERROR_NONE;
    }

    error_t commandWait(const Tokens& tokens) {
        if (tokens.size() < 2) {
            return usage("wait app|running|stopped|settle|gone|<selector> ...");
        }
        const char* kind = tokens[1].value.c_str();
        int32_t timeout = 0;
        if (strcmp(kind, "app") == 0) {
            if (tokens.size() < 3 || tokens.size() > 4 || !optionalDuration(tokens, 3, timeout)) {
                return usage("wait app <app id> [timeout ms]");
            }
            return actionWaitApp(session, tokens[2].value.c_str(), static_cast<uint32_t>(timeout));
        }
        if (strcmp(kind, "running") == 0 || strcmp(kind, "stopped") == 0) {
            if (tokens.size() < 3 || tokens.size() > 4 || !optionalDuration(tokens, 3, timeout)) {
                return usage("wait running|stopped <app id> [timeout ms]");
            }
            return actionWaitAppRunning(session, tokens[2].value.c_str(), strcmp(kind, "running") == 0, static_cast<uint32_t>(timeout));
        }
        if (strcmp(kind, "settle") == 0) {
            int32_t quiet = 300;
            if (tokens.size() > 4 || !optionalDuration(tokens, 2, quiet) || !optionalDuration(tokens, 3, timeout)) {
                return usage("wait settle [quiet ms] [timeout ms]");
            }
            return actionWaitSettled(session, static_cast<uint32_t>(quiet), static_cast<uint32_t>(timeout));
        }
        if (strcmp(kind, "gone") == 0) {
            if (tokens.size() < 3 || tokens.size() > 4 || !optionalDuration(tokens, 3, timeout)) {
                return usage("wait gone <selector> [timeout ms]");
            }
            return actionWaitFor(session, tokens[2].raw.c_str(), false, static_cast<uint32_t>(timeout));
        }
        if (tokens.size() > 3 || !optionalDuration(tokens, 2, timeout)) {
            return usage("wait <selector> [timeout ms]");
        }
        return actionWaitFor(session, tokens[1].raw.c_str(), true, static_cast<uint32_t>(timeout));
    }

    error_t execute(const Tokens& tokens) {
        const char* command = tokens[0].value.c_str();
        const size_t count = tokens.size();
        int32_t a = 0;
        int32_t b = 0;
        int32_t c = 0;
        int32_t d = 0;

        if (strcmp(command, "try") == 0) {
            if (count < 2) {
                return usage("try <command> ...");
            }
            const Tokens rest(tokens.begin() + 1, tokens.end());
            execute(rest);
            session->lastError[0] = '\0';
            return ERROR_NONE;
        }
        if (strcmp(command, "check") == 0) {
            return commandCheck(tokens);
        }
        if (strcmp(command, "wait") == 0) {
            return commandWait(tokens);
        }
        if (strcmp(command, "require") == 0) {
            if (count != 3 || strcmp(tokens[1].value.c_str(), "app") != 0) {
                return usage("require app <app id>");
            }
            if (!actionIsAppInstalled(tokens[2].value.c_str())) {
                printf("SKIP %s:%u: this device has no app '%s'\n", source, static_cast<unsigned>(line), tokens[2].value.c_str());
                session->skipped = true;
            }
            return ERROR_NONE;
        }
        if (strcmp(command, "start") == 0) {
            if (count < 2 || count - 2 > MAX_ARGUMENTS) {
                return usage("start <app id> [arguments]");
            }
            const char* arguments[MAX_ARGUMENTS];
            for (size_t i = 2; i < count; i++) {
                arguments[i - 2] = tokens[i].value.c_str();
            }
            return actionAppStart(session, tokens[1].value.c_str(), static_cast<int>(count - 2), arguments);
        }
        if (strcmp(command, "stop") == 0) {
            return count == 2 ? actionAppStop(session, tokens[1].value.c_str()) : usage("stop <app id>");
        }
        if (strcmp(command, "timeout") == 0) {
            if (count != 2 || !number(tokens[1], a) || a <= 0) {
                return usage("timeout <ms>");
            }
            session->timeoutMs = static_cast<uint32_t>(a);
            return ERROR_NONE;
        }
        if (strcmp(command, "sleep") == 0) {
            if (count != 2 || !number(tokens[1], a) || a < 0) {
                return usage("sleep <ms>");
            }
            return sessionDelay(session, static_cast<uint32_t>(a));
        }
        if (strcmp(command, "click") == 0) {
            return count == 2 ? actionClick(session, tokens[1].raw.c_str()) : usage("click <selector>");
        }
        if (strcmp(command, "longpress") == 0) {
            return count == 2 ? actionLongPress(session, tokens[1].raw.c_str()) : usage("longpress <selector>");
        }
        if (strcmp(command, "tap") == 0) {
            if (count != 3 || !number(tokens[1], a) || !number(tokens[2], b)) {
                return usage("tap <x> <y>");
            }
            return actionTap(session, a, b);
        }
        if (strcmp(command, "swipe") == 0) {
            int32_t duration = 300;
            if (count < 5 || count > 6 || !number(tokens[1], a) || !number(tokens[2], b) ||
                !number(tokens[3], c) || !number(tokens[4], d) || !optionalNumber(tokens, 5, duration) || duration < 0) {
                return usage("swipe <x1> <y1> <x2> <y2> [ms]");
            }
            return actionSwipe(session, a, b, c, d, static_cast<uint32_t>(duration));
        }
        if (strcmp(command, "type") == 0) {
            return count == 2 ? actionTypeText(session, tokens[1].value.c_str()) : usage("type \"text\"");
        }
        if (strcmp(command, "key") == 0) {
            uint32_t code = 0;
            if (count != 2 || !keyCode(tokens[1].value.c_str(), code)) {
                return usage("key enter|esc|tab|backspace|delete|up|down|left|right|home|end|next|previous|space|<character>");
            }
            return actionKey(session, code);
        }
        if (strcmp(command, "settext") == 0) {
            return count == 3 ? actionSetText(session, tokens[1].raw.c_str(), tokens[2].value.c_str()) : usage("settext <selector> \"text\"");
        }
        if (strcmp(command, "dump") == 0) {
            if (count > 2) {
                return usage("dump [selector]");
            }
            return actionDump(session, count == 2 ? tokens[1].raw.c_str() : nullptr);
        }
        if (strcmp(command, "print") == 0) {
            for (size_t i = 1; i < count; i++) {
                printf("%s%s", tokens[i].value.c_str(), i + 1 < count ? " " : "");
            }
            printf("\n");
            fflush(stdout);
            return ERROR_NONE;
        }
        return fail(ERROR_INVALID_ARGUMENT, "unknown command '%s'", command);
    }

public:
    Interpreter(Session* session, const char* source) : session(session), source(source) {}

    error_t run(const char* script) {
        Tokenizer tokenizer(script);
        Tokens tokens;
        while (!session->skipped && tokenizer.next(tokens, line)) {
            session->lastError[0] = '\0';
            error_t error = sessionCheckStopped(session);
            if (error == ERROR_NONE) {
                error = execute(tokens);
            }
            if (error != ERROR_NONE) {
                printf("ERROR %s:%u: %s\n", source, static_cast<unsigned>(line), session->lastError[0] != '\0' ? session->lastError : error_to_string(error));
                return error;
            }
        }
        if (tokenizer.unterminated) {
            const error_t error = fail(ERROR_INVALID_ARGUMENT, "a closing quote is missing");
            printf("ERROR %s:%u: %s\n", source, static_cast<unsigned>(line), session->lastError);
            return error;
        }
        return ERROR_NONE;
    }
};

}

error_t scriptRun(Session* session, const char* script, const char* sourceName) {
    Interpreter interpreter(session, sourceName);
    return interpreter.run(script);
}

} // namespace tt::app::automatron

#endif
