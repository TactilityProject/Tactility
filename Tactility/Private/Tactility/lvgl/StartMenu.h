#pragma once

namespace tt::lvgl {

/**
 * Shows the start menu: the apps by category, a search field for apps and settings, and a button that opens the settings.
 * @warning Caller must hold the LVGL lock.
 */
void startMenuShow();

}
