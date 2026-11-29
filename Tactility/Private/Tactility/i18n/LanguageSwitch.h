#pragma once

#include <Tactility/settings/Language.h>

namespace tt::i18n {

/**
 * Sets the language and loads its fonts: loads the catalogs of its language pack, saves the setting,
 * generates the fonts that the language needs and restarts LVGL with them, which rebuilds the windows.
 * @param[in] language the language
 * @param[in] restartUi true to also restart LVGL when the fonts stay the same, so the windows show the texts of the language
 * @param[in] onlyIfSaved true to only set the language when it is the saved one, e.g. for one that was saved before its pack
 * was installed, which the user may have changed meanwhile
 * Generating fonts can take a while: it runs on a thread of its own and this function waits for it.
 * Must not be called on the LVGL thread or with the LVGL lock held.
 * @return false when the setting couldn't be saved, or the catalogs couldn't be loaded or the fonts made. The language stays
 * as it was then.
 */
bool switchLanguage(settings::Language language, bool restartUi = false, bool onlyIfSaved = false);

}
