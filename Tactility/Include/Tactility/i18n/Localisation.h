#pragma once

#include <localisation/localisation.h>

#include <initializer_list>
#include <string>
#include <string_view>

namespace tt::i18n {

/**
 * Replaces every "{}" in a translated text by the next argument, in order.
 * Unlike std::format() a faulty translation can't make it fail: surplus placeholders stay and surplus arguments are ignored.
 */
::std::string format(const char* text, ::std::initializer_list<::std::string_view> arguments);

}
