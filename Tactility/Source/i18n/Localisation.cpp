#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include <Tactility/TactilityPrivate.h>
#include <Tactility/i18n/AppTranslations.h>
#include <Tactility/i18n/LanguagePack.h>
#include <Tactility/i18n/Localisation.h>
#include <Tactility/settings/Language.h>


#include <localisation/localisation.h>

#include <tactility/log.h>

#include <cstring>

namespace tt {

constexpr auto* TAG = "Localisation";

void initLocalisation() {
#ifdef CONFIG_TT_LANGUAGE_SELECTION
    i18n::initAppTranslations();
    const auto language = settings::getLanguage();
    if (const char* pack_locale = i18n::getLanguagePackLocale(language)) {
        i18n::loadLanguagePackCatalogs(pack_locale);
    }
    const auto locale = settings::toString(language);
    if (localisation_set_locale(locale.c_str()) != ERROR_NONE) {
        LOG_E(TAG, "Failed to set locale %s", locale.c_str());
    }
#endif
}

} // namespace

namespace tt::i18n {

::std::string format(const char* text, ::std::initializer_list<::std::string_view> arguments) {
    ::std::string result;
    auto argument = arguments.begin();
    for (const char* c = text; *c != '\0'; c++) {
        if (c[0] == '{' && c[1] == '}' && argument != arguments.end()) {
            result += *argument++;
            c++;
        } else {
            result += *c;
        }
    }
    return result;
}

}
