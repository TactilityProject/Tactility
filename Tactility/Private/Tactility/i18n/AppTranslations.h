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
 * @return the domain, which has the catalogs of the packs while an app that uses it runs. Otherwise, e.g. when its texts are
 * shown outside of its app, it only has the catalogs of the firmware. The domain is never closed, so the pointer stays valid.
 * Doesn't read files, so it can be called on the LVGL thread.
 */
L10nDomain* getAppDomain(const char* name);

/** Adds the Setup catalogs that were loaded since, see loadLanguageSetupCatalogs(), to the domains. Doesn't read files. */
void reopenAppDomains();

/**
 * Reads the catalogs of the packs again for the domains of the running apps, e.g. after a pack of the current locale was
 * installed, which a change of the locale would otherwise do. Reads files, so it must not run under the LVGL lock.
 */
void refreshAppDomains();

}
