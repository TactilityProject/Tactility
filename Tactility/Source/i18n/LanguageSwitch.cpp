#include <Tactility/i18n/LanguageSwitch.h>

#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/lvgl/Lvgl.h>

#include <tactility/concurrent/thread.h>
#include <tactility/log.h>

namespace tt::i18n {

constexpr auto* TAG = "LanguageSwitch";
/** Generating fonts needs more stack than app tasks have */
constexpr size_t FONT_THREAD_STACK_SIZE = 8192;

namespace {

struct FontJob {
    lvgl::FontConfiguration configuration;
    bool succeeded = false;
};

int32_t fontThreadMain(void* context) {
    auto* job = static_cast<FontJob*>(context);
    job->succeeded = lvgl::updateFontCache(job->configuration);
    return 0;
}

bool updateFontCacheOnThread(FontJob& job) {
    Thread* thread = thread_alloc();
    if (thread == nullptr) {
        return false;
    }
    thread_set_name(thread, "language_fonts");
    thread_set_stack_size(thread, FONT_THREAD_STACK_SIZE);
    thread_set_main_function(thread, fontThreadMain, &job);
    if (thread_start(thread) != ERROR_NONE) {
        thread_free(thread);
        return false;
    }
    thread_join(thread, portMAX_DELAY, pdMS_TO_TICKS(10));
    thread_free(thread);
    return job.succeeded;
}

}

bool switchLanguage(settings::Language language, bool restartUi, bool onlyIfSaved) {
    const auto active = lvgl::getFontConfiguration();
    FontJob job { active };
    lvgl::setLanguageFont(job.configuration, language);
    const bool fontsChanged = !(job.configuration == active);
    if (fontsChanged && !updateFontCacheOnThread(job)) {
        LOG_E(TAG, "Failed to make the fonts of %s", settings::toString(language).c_str());
        return false;
    }
#ifdef TT_LANGUAGE_PACKS
    // Without the catalog of the system, the language would only show the texts in English
    if (const char* locale = getLanguagePackLocale(language); locale != nullptr && !loadLanguagePackCatalogs(locale)) {
        LOG_E(TAG, "Failed to load the catalogs of %s", locale);
        return false;
    }
#endif
    if (!(onlyIfSaved ? settings::compareAndSetLanguage(language, language) : settings::setLanguage(language))) {
        return false;
    }
    if (fontsChanged || restartUi) {
        LOG_I(TAG, "Restarting LVGL with %s", settings::toString(language).c_str());
        lvgl::stop();
        lvgl::loadFonts(job.configuration);
        lvgl::start();
    }
    return true;
}

}
