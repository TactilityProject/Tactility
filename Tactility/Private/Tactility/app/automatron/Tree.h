// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lvgl.h>

#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <cstdint>

namespace tt::app::automatron {

/** All functions here require the LVGL lock */

struct ObjectInfo {
    /** Class name without the "lv_" prefix, e.g. "button", "label", "list_button" */
    char type[32];
    /** Own text, or the text of the first child label of a clickable object. Truncated. */
    char text[128];
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    bool visible;
    bool clickable;
    bool checked;
    bool disabled;
    bool focused;
};

using ObjectList = std::vector<lv_obj_t*>;

/** The active screen and the top layer */
void treeGetRoots(ObjectList& roots);

/** Class name without the "lv_" prefix */
const char* treeTypeName(const lv_obj_t* object);

/** @return true when the class of @a object or one of its base classes has @a type as name (without "lv_") */
bool treeIsType(const lv_obj_t* object, const char* type);

/** Own text of labels, textareas, checkboxes and dropdowns. The text can be in @a buffer. @return nullptr for other objects */
const char* treeOwnText(lv_obj_t* object, std::string& buffer);

/** Own text, or the text of the first direct child with text for a clickable object. @return nullptr when it has none */
const char* treeText(lv_obj_t* object, std::string& buffer);

/** The part of @a object that is shown: clipped by its ancestors and the display. @return false when nothing is shown */
bool treeVisibleArea(lv_obj_t* object, lv_area_t* outArea);

void treeFillInfo(lv_obj_t* object, ObjectInfo* info);

/** Calls @a visit for @a root and its descendants in tree order. Stops when @a visit returns false. */
template<typename Visit>
bool treeWalk(lv_obj_t* root, Visit&& visit) {
    if (!visit(root)) {
        return false;
    }
    const uint32_t count = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < count; i++) {
        if (!treeWalk(lv_obj_get_child(root, static_cast<int32_t>(i)), visit)) {
            return false;
        }
    }
    return true;
}

/** Hash of the visible objects (type, area, state, text) */
uint32_t treeSignature();

/** Writes one line per object of @a root and its descendants */
void treeDump(lv_obj_t* root, void (*write)(const char* line, void* context), void* context);

} // namespace tt::app::automatron
