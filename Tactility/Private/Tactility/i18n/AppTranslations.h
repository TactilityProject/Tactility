#pragma once

#include <localisation/localisation.h>

#include <cstddef>

/**
 * The translations of the built-in apps (Translations/<domain>, see L10N_APP in AppDomain.h) come from the language packs
 * (LanguagePack.h). An app's domains are opened when its task starts and closed when its last instance ended, so their
 * catalogs only take memory while the app runs. Opening reads the catalog of the current locale, so it happens on the app's
 * task and never on the LVGL thread.
 */
namespace tt::i18n {

/** An app and the domains of the texts that it shows */
struct AppTranslation {
    const char* appId;
    const char* domains[3];
};

/** @return the domains of the built-in apps */
const AppTranslation* getAppTranslations(size_t& count);

/** @return the domains that stay open, for texts that are shown outside of an app */
const char* const* getPermanentDomains(size_t& count);

/** Opens the domains that stay open and opens the domains of an app when it starts, see app_scheduler_set_task_hook() */
void initAppTranslations();

/**
 * @return the domain, which is open while an app that uses it runs. A domain that isn't open, e.g. when its texts are shown
 * outside of its app, only has the catalogs of the firmware. Doesn't read files, so it can be called on the LVGL thread.
 */
L10nDomain* getAppDomain(const char* name);

/** Opens the domains that are open again, e.g. after loadLanguageSetupCatalogs(). Reads files. */
void reopenAppDomains();

}
