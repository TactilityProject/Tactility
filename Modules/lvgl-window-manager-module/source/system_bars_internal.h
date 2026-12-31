// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <lvgl_window_manager/system_bars.h>

#include <tactility/std/string.hpp>

/** What a window, or the content of a dialog, shows in the page bar */
struct SystemBarsPage {
    SystemBarsCallback onMain = nullptr;
    void* mainUserData = nullptr;
    /** Empty when there's no main action */
    tt::std::string mainIcon;
    SystemBarsCallback onPrevious = nullptr;
    SystemBarsCallback onNext = nullptr;
    void* pageUserData = nullptr;
    bool pageButtonsVisible = false;
    /** The buttons in the header of the window, which are used instead of the ones of the page bar. NULL when it has none. */
    lv_obj_t* headerMainButton = nullptr;
    lv_obj_t* headerPreviousButton = nullptr;
    lv_obj_t* headerNextButton = nullptr;
};

/** Shows the page of a window, or an empty one for NULL. The page must stay valid until it's replaced. Call with the LVGL lock held. */
void system_bars_show_page(SystemBarsPage* page);

/**
 * Makes the functions of system_bars.h change this page, also when it isn't shown, or the shown one for NULL.
 * Call with the LVGL lock held. @return the previous one
 */
SystemBarsPage* system_bars_set_target_page(SystemBarsPage* page);

/**
 * Shows the page in buttons of the header of its window instead of in the page bar, until one of them is deleted.
 * The first child of the main button is the label with its icon. Call with the LVGL lock held.
 */
void system_bars_set_header_buttons(SystemBarsPage* page, lv_obj_t* main, lv_obj_t* previous, lv_obj_t* next);

/** Shows an empty page for a dialog until it is called with false. Call with the LVGL lock held. */
void system_bars_show_dialog_page(bool shown);

/** Moves the bars to the focus group of the window that has the focus. Call with the LVGL lock held. */
void system_bars_set_group(lv_group_t* group);

/**
 * Call with the LVGL lock held.
 * @return true when a press of a window at this point of the display is left to the swipe down that opens the system menu
 */
bool system_bars_is_swipe_zone_on_window(const lv_point_t& point);

/** Called by the window manager after a window's widgets were built, with the LVGL lock held */
void system_bars_window_built();

/** Releases the root layout before it is deleted, with the LVGL lock held */
void system_bars_detach();
