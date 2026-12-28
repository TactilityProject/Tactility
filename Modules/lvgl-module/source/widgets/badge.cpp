// SPDX-License-Identifier: Apache-2.0
#define LV_USE_PRIVATE_API 1 // For the lv_obj_class_t declaration

#include <lvgl/widgets/badge.h>

static void badge_constructor(const lv_obj_class_t* class_p, lv_obj_t* obj) {
    LV_UNUSED(class_p);
    lv_obj_set_clickable(obj, false);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_ignore_layout(obj, true);
}

// Not static: the theme styles badges by this class
extern "C" const lv_obj_class_t lvgl_badge_class = {
    .base_class = &lv_obj_class,
    .constructor_cb = badge_constructor,
    .destructor_cb = nullptr,
    .event_cb = nullptr,
    .user_data = nullptr,
    .name = "badge",
    .width_def = 0,
    .height_def = 0,
    .editable = LV_OBJ_CLASS_EDITABLE_INHERIT,
    .group_def = LV_OBJ_CLASS_GROUP_DEF_FALSE,
    .instance_size = 0,
    .theme_inheritable = LV_OBJ_CLASS_THEME_INHERITABLE_FALSE
};

lv_obj_t* lvgl_badge_create(lv_obj_t* parent) {
    lv_obj_t* obj = lv_obj_class_create_obj(&lvgl_badge_class, parent);
    lv_obj_class_init_obj(obj);
    return obj;
}

extern "C" const lv_obj_class_t lvgl_warning_badge_class;

static void warning_badge_draw(lv_obj_t* obj, lv_layer_t* layer) {
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    const int32_t width = lv_area_get_width(&area);
    const int32_t height = lv_area_get_height(&area);
    if (width <= 0 || height <= 0) return;

    lv_draw_triangle_dsc_t triangle;
    lv_draw_triangle_dsc_init(&triangle);
    triangle.color = lv_obj_get_style_bg_color(obj, LV_PART_MAIN);
    triangle.opa = lv_obj_get_style_opa_recursive(obj, LV_PART_MAIN);
    triangle.p[0].x = area.x1 + width / 2;
    triangle.p[0].y = area.y1;
    triangle.p[1].x = area.x2;
    triangle.p[1].y = area.y2;
    triangle.p[2].x = area.x1;
    triangle.p[2].y = area.y2;
    lv_draw_triangle(layer, &triangle);

    // The mark sits in the lower part of the triangle, where it is widest
    lv_draw_rect_dsc_t mark;
    lv_draw_rect_dsc_init(&mark);
    mark.bg_color = lv_obj_get_style_text_color(obj, LV_PART_MAIN);
    mark.bg_opa = triangle.opa;
    mark.radius = LV_RADIUS_CIRCLE;
    const int32_t stroke = LV_MAX(width / 8, 1);
    const int32_t centerX = area.x1 + width / 2;
    lv_area_t bar = {
        .x1 = centerX - stroke / 2,
        .y1 = area.y1 + height * 3 / 8,
        .x2 = centerX - stroke / 2 + stroke - 1,
        .y2 = area.y1 + height * 11 / 16,
    };
    lv_draw_rect(layer, &mark, &bar);
    lv_area_t dot = {
        .x1 = bar.x1,
        .y1 = area.y1 + height * 13 / 16 - stroke / 2,
        .x2 = bar.x2,
        .y2 = area.y1 + height * 13 / 16 - stroke / 2 + stroke - 1,
    };
    lv_draw_rect(layer, &mark, &dot);
}

static void warning_badge_event(const lv_obj_class_t* class_p, lv_event_t* event) {
    LV_UNUSED(class_p);
    // The triangle replaces the rectangle of the base class
    if (lv_event_get_code(event) == LV_EVENT_DRAW_MAIN) {
        warning_badge_draw(lv_event_get_current_target_obj(event), lv_event_get_layer(event));
        return;
    }
    lv_obj_event_base(&lvgl_warning_badge_class, event);
}

// Not static: the theme styles warning badges by this class
extern "C" const lv_obj_class_t lvgl_warning_badge_class = {
    .base_class = &lv_obj_class,
    .constructor_cb = badge_constructor,
    .destructor_cb = nullptr,
    .event_cb = warning_badge_event,
    .user_data = nullptr,
    .name = "warning_badge",
    .width_def = 0,
    .height_def = 0,
    .editable = LV_OBJ_CLASS_EDITABLE_INHERIT,
    .group_def = LV_OBJ_CLASS_GROUP_DEF_FALSE,
    .instance_size = 0,
    .theme_inheritable = LV_OBJ_CLASS_THEME_INHERITABLE_FALSE
};

lv_obj_t* lvgl_warning_badge_create(lv_obj_t* parent) {
    lv_obj_t* obj = lv_obj_class_create_obj(&lvgl_warning_badge_class, parent);
    lv_obj_class_init_obj(obj);
    return obj;
}
