#pragma once

namespace tt::lvgl {

/**
 * Shows a button for every open window in the statusbar. It is deleted along with the statusbar.
 * Pressing a button shows its window, or minimizes it when it is the topmost one. When there is no room for all of them,
 * the last button opens a list of the windows.
 * @warning Caller must hold the LVGL lock.
 */
void windowListCreate();

}
