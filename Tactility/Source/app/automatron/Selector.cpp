// SPDX-License-Identifier: GPL-3.0-or-later
#include <Tactility/TactilityConfig.h>

#if TT_FEATURE_AUTOMATRON_ENABLED

#include <Tactility/app/automatron/Selector.h>
#include <Tactility/app/automatron/Escape.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace tt::app::automatron {

namespace {

constexpr size_t TEXT_BUFFER_SIZE = 128;

class Parser {
    const char* text;
    size_t position = 0;
    char* error;
    size_t errorSize;

public:
    Parser(const char* text, char* error, size_t errorSize) : text(text), error(error), errorSize(errorSize) {}

    bool fail(const char* message) {
        snprintf(error, errorSize, "column %u: %s", static_cast<unsigned>(position + 1), message);
        return false;
    }

    char peek() const { return text[position]; }

    bool atEnd() const { return text[position] == '\0'; }

    void skipSpaces() {
        while (text[position] == ' ' || text[position] == '\t') {
            position++;
        }
    }

    bool consume(const char* token) {
        const size_t length = strlen(token);
        if (strncmp(text + position, token, length) == 0) {
            position += length;
            return true;
        }
        return false;
    }

    bool isWordChar(char c) const {
        return isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
    }

    std::string word() {
        std::string result;
        while (isWordChar(peek())) {
            result += peek();
            position++;
        }
        return result;
    }

    bool quoted(std::string& out) {
        if (!consume("\"")) {
            return fail("expected '\"'");
        }
        while (!atEnd() && peek() != '"') {
            if (peek() == '\\' && text[position + 1] != '\0') {
                position = appendEscape(text, position, out);
            } else {
                out += peek();
                position++;
            }
        }
        if (!consume("\"")) {
            return fail("missing closing '\"'");
        }
        return true;
    }

    bool number(int32_t& out) {
        char* end = nullptr;
        errno = 0;
        const long value = strtol(text + position, &end, 10);
        if (end == text + position || errno == ERANGE || value < 0 || value > INT32_MAX) {
            return fail("expected a number from 0 to 2147483647");
        }
        position = end - text;
        out = static_cast<int32_t>(value);
        return true;
    }

    bool filter(Step& step) {
        Filter result;
        result.negate = consume("!");
        const std::string name = word();
        if (name == "text") {
            if (consume("*=")) {
                result.kind = FilterKind::TextContains;
            } else if (consume("=")) {
                result.kind = FilterKind::TextEquals;
            } else {
                return fail("expected '=' or '*='");
            }
            if (!quoted(result.text)) {
                return false;
            }
        } else if (name == "checked") {
            result.kind = FilterKind::Checked;
        } else if (name == "disabled") {
            result.kind = FilterKind::Disabled;
        } else if (name == "focused") {
            result.kind = FilterKind::Focused;
        } else if (name == "clickable") {
            result.kind = FilterKind::Clickable;
        } else if (name == "visible") {
            result.kind = FilterKind::Visible;
            // An explicit visibility filter replaces the default
            step.any = true;
        } else {
            return fail("unknown filter, expected text, checked, disabled, focused, clickable or visible");
        }
        if (!consume("]")) {
            return fail("expected ']'");
        }
        step.filters.push_back(::std::move(result));
        return true;
    }

    bool pseudo(Step& step) {
        const std::string name = word();
        if (name == "any") {
            step.any = true;
            return true;
        }
        int32_t* target = nullptr;
        if (name == "nth") {
            target = &step.nth;
        } else if (name == "index") {
            target = &step.index;
        } else {
            return fail("unknown pseudo-class, expected :nth(n), :index(n) or :any");
        }
        if (!consume("(") || !number(*target) || !consume(")")) {
            return error[0] != '\0' ? false : fail("expected (number)");
        }
        return true;
    }

    bool step(Step& result) {
        if (peek() == '"') {
            Filter shorthand;
            shorthand.kind = FilterKind::OwnTextEquals;
            if (!quoted(shorthand.text)) {
                return false;
            }
            result.filters.push_back(::std::move(shorthand));
        } else if (!consume("*")) {
            result.type = word();
            if (result.type.empty()) {
                return fail("expected a type, '*' or a quoted text");
            }
        }
        while (true) {
            if (consume("[")) {
                if (!filter(result)) {
                    return false;
                }
            } else if (consume(":")) {
                if (!pseudo(result)) {
                    return false;
                }
            } else {
                return true;
            }
        }
    }

    bool path(Path& result) {
        skipSpaces();
        const size_t start = position;
        const std::string first = word();
        if (first == "screen" && peek() != '[' && peek() != ':') {
            result.root = Root::Screen;
        } else if (first == "top" && peek() != '[' && peek() != ':') {
            result.root = Root::Top;
        } else {
            position = start;
        }

        bool needStep = result.root == Root::Any;
        while (true) {
            const size_t beforeSpaces = position;
            skipSpaces();
            Combinator combinator = Combinator::Descendant;
            if (consume(">")) {
                combinator = Combinator::Child;
                skipSpaces();
            } else if (atEnd() || peek() == ',') {
                if (needStep) {
                    return fail("expected a type, '*' or a quoted text");
                }
                return true;
            } else if (position == beforeSpaces && !result.steps.empty()) {
                return fail("expected a space, '>' or ','");
            }
            Step parsed;
            parsed.combinator = combinator;
            if (!step(parsed)) {
                return false;
            }
            result.steps.push_back(::std::move(parsed));
            needStep = false;
        }
    }

    bool selector(Selector& result) {
        error[0] = '\0';
        while (true) {
            Path parsed;
            if (!path(parsed)) {
                return false;
            }
            result.paths.push_back(::std::move(parsed));
            if (atEnd()) {
                return true;
            }
            consume(",");
        }
    }
};

bool textMatches(const char* text, const Filter& filter) {
    if (text == nullptr) {
        return false;
    }
    if (filter.kind == FilterKind::TextContains) {
        return strstr(text, filter.text.c_str()) != nullptr;
    }
    return strcmp(text, filter.text.c_str()) == 0;
}

bool filterMatches(lv_obj_t* object, const Filter& filter) {
    char buffer[TEXT_BUFFER_SIZE];
    bool result = false;
    switch (filter.kind) {
        case FilterKind::Checked:
            result = lv_obj_has_state(object, LV_STATE_CHECKED);
            break;
        case FilterKind::Disabled:
            result = lv_obj_has_state(object, LV_STATE_DISABLED);
            break;
        case FilterKind::Focused:
            result = lv_obj_has_state(object, LV_STATE_FOCUSED);
            break;
        case FilterKind::Clickable:
            result = lv_obj_is_clickable(object);
            break;
        case FilterKind::Visible: {
            lv_area_t area;
            result = treeVisibleArea(object, &area);
            break;
        }
        case FilterKind::TextEquals:
        case FilterKind::TextContains:
            result = textMatches(treeText(object, buffer, sizeof(buffer)), filter);
            break;
        case FilterKind::OwnTextEquals:
            result = textMatches(treeOwnText(object, buffer, sizeof(buffer)), filter);
            break;
    }
    return result != filter.negate;
}

bool stepMatches(lv_obj_t* object, const Step& step) {
    if (!step.type.empty() && !treeIsType(object, step.type.c_str())) {
        return false;
    }
    if (step.index >= 0 && lv_obj_get_index(object) != step.index) {
        return false;
    }
    if (!step.any) {
        lv_area_t area;
        if (!treeVisibleArea(object, &area)) {
            return false;
        }
    }
    for (const Filter& filter : step.filters) {
        if (!filterMatches(object, filter)) {
            return false;
        }
    }
    return true;
}

void addUnique(ObjectList& list, lv_obj_t* object) {
    if (::std::find(list.begin(), list.end(), object) == list.end()) {
        list.push_back(object);
    }
}

/** Matches of @a step below @a context, or including @a context itself when @a includeSelf */
void matchStep(lv_obj_t* context, const Step& step, bool includeSelf, ObjectList& results) {
    ObjectList matches;
    if (step.combinator == Combinator::Child && !includeSelf) {
        const uint32_t count = lv_obj_get_child_count(context);
        for (uint32_t i = 0; i < count; i++) {
            lv_obj_t* child = lv_obj_get_child(context, static_cast<int32_t>(i));
            if (stepMatches(child, step)) {
                matches.push_back(child);
            }
        }
    } else {
        treeWalk(context, [&](lv_obj_t* object) {
            if ((includeSelf || object != context) && stepMatches(object, step)) {
                matches.push_back(object);
            }
            return true;
        });
    }

    if (step.nth >= 0) {
        if (static_cast<size_t>(step.nth) < matches.size()) {
            addUnique(results, matches[step.nth]);
        }
        return;
    }
    for (lv_obj_t* object : matches) {
        addUnique(results, object);
    }
}

void matchPath(const Path& path, ObjectList& results) {
    ObjectList roots;
    treeGetRoots(roots);
    ObjectList contexts;
    if (path.root == Root::Screen && !roots.empty()) {
        contexts.push_back(roots[0]);
    } else if (path.root == Root::Top && roots.size() > 1) {
        contexts.push_back(roots[1]);
    } else if (path.root == Root::Any) {
        contexts = roots;
    }

    bool first = true;
    for (const Step& step : path.steps) {
        ObjectList next;
        for (lv_obj_t* context : contexts) {
            matchStep(context, step, first && path.root == Root::Any, next);
        }
        contexts = ::std::move(next);
        first = false;
    }
    for (lv_obj_t* object : contexts) {
        addUnique(results, object);
    }
}

}

bool selectorParse(const char* text, Selector& selector, char* error, size_t errorSize) {
    Parser parser(text, error, errorSize);
    return parser.selector(selector);
}

void selectorMatch(const Selector& selector, ObjectList& results) {
    ObjectList unordered;
    for (const Path& path : selector.paths) {
        matchPath(path, unordered);
    }
    if (unordered.size() <= 1) {
        results = ::std::move(unordered);
        return;
    }
    // Several paths or contexts can find objects out of tree order
    ObjectList roots;
    treeGetRoots(roots);
    for (lv_obj_t* root : roots) {
        treeWalk(root, [&](lv_obj_t* object) {
            if (::std::find(unordered.begin(), unordered.end(), object) != unordered.end()) {
                results.push_back(object);
            }
            return results.size() < unordered.size();
        });
    }
}

} // namespace tt::app::automatron

#endif
