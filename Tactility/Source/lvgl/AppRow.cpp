#include <Tactility/lvgl/AppRow.h>

#include <Tactility/app/launcher/LauncherMode.h>

#include <lvgl/fonts.h>
#include <lvgl/icons/shared.h>
#include <lvgl/widgets/list.h>

namespace tt::lvgl {

static void onIconDeleted(lv_event_t* event) {
    lv_image_set_src(lv_event_get_target_obj(event), nullptr);
    lv_draw_buf_destroy(static_cast<lv_draw_buf_t*>(lv_event_get_user_data(event)));
}

// The colours of the theme can change while the icon is shown
static void updateIconColor(lv_event_t* event) {
    lv_obj_t* image = lv_event_get_target_obj(event);
    const lv_color_t color = lv_obj_get_style_text_color(lv_obj_get_parent(image), LV_PART_MAIN);
    if (!lv_color_eq(color, lv_obj_get_style_image_recolor(image, LV_PART_MAIN))) {
        lv_obj_set_style_image_recolor(image, color, LV_STATE_DEFAULT);
    }
}

lv_obj_t* createAppRow(lv_obj_t* list, const char* appId, const char* name, int32_t iconSize) {
    lv_obj_t* row = lvgl_list_add_button(list, nullptr, nullptr);
    lv_obj_set_style_pad_column(row, LV_DPX(8), LV_STATE_DEFAULT);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    bool recolor = false;
    lv_draw_buf_t* icon = app::launcher::copyAppIcon(appId, static_cast<uint32_t>(iconSize), &recolor);
    lv_obj_t* image = lv_image_create(row);
    if (icon != nullptr) {
        lv_image_set_src(image, icon);
        lv_obj_add_event_cb(image, onIconDeleted, LV_EVENT_DELETE, icon);
    } else {
        lv_obj_set_style_text_font(image, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
        lv_image_set_src(image, LVGL_ICON_SHARED_DEPLOYED_CODE);
        lv_obj_set_size(image, iconSize, iconSize);
    }
    if (recolor) {
        lv_obj_set_style_image_recolor(image, lv_obj_get_style_text_color(row, LV_PART_MAIN), LV_STATE_DEFAULT);
        lv_obj_set_style_image_recolor_opa(image, LV_OPA_COVER, LV_STATE_DEFAULT);
        lv_obj_add_event_cb(image, updateIconColor, LV_EVENT_STYLE_CHANGED, nullptr);
    }

    lv_obj_t* label = lv_label_create(row);
    lv_label_set_text(label, name);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_flex_grow(label, 1);
    return row;
}

}
