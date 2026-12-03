#pragma once

#include <app/manifest.h>

#include <string>

/**
 * The translated names of the installed apps. A package can translate the name of each of its apps in its
 * manifest.properties, see app_package_manifest_get_localised_name(). The names of the built-in apps are translated by
 * the language packs instead.
 * Only the names of the current locale are kept in memory, and only for the apps that have one.
 */
namespace tt::i18n {

/** Reads the translated names of the installed apps for the current locale. Reads files: run it on the file operations task. */
void loadAppNames();

/** @return false when the names were read for another locale than the current one, or weren't read yet. Doesn't read files. */
bool areAppNamesCurrent();

/** @return the translated name of an installed app, or an empty string when it has none. Doesn't read files. */
std::string getTranslatedAppName(const char* appId);

/**
 * @return the name of the app: translated by the language packs for the built-in apps, and by their manifest for the apps
 * of packages (once loadAppNames() read them). Doesn't read files.
 */
std::string getAppName(const ::AppManifest& manifest);

}
