# Translations

Tactility uses gettext style translations: the English text in the source code is the key, and a missing translation shows the English text.

```cpp
#include <localisation/tr.h>

lv_label_set_text(label, tr("Delete"));
alertdialog::start(id, tr("Are you sure?"), tt::i18n::format(tr("Delete {}?"), { name }), buttons);
```

- Use `trc("context", "Open")` when one English word has more than one meaning.
- Put `{}` placeholders in the text instead of concatenating strings, so a translation can change the word order. Use `tt::i18n::format()` to fill them in.
- Don't translate text that is built from parts or that is a file name, id or log message.

## Files

`Translations/<domain>/<locale>.po` holds the translations of Tactility, for example `Translations/tactility/nl-NL.po`. The `tactility` domain is shared by every app. Each app of Tactility has its own domain, a folder named after it like `Translations/setup/`. A text that an app's domain lacks falls back to the `tactility` domain, so put texts that several apps use ("Brightness", "Never", colour names) there. The `apps` domain holds the names of the built-in apps, which the Launcher shows. They are standard PO files: edit them with a text editor or a tool like Poedit.
English needs no file. A region falls back to the file of its language (`nl.po` serves `nl-NL`).

They aren't part of the firmware: each language other than English is a language pack, a tar archive with a catalog per domain
and, for a language whose characters the system fonts don't have, its font (cut from the source font in `Tactility/Fonts/`).
Each pack has an id, the CRC32 of what it's made from, which the firmware build computes (`Buildscripts/languages.py`).
The firmware publish pipeline builds the packs with `Buildscripts/language-pack.py` (requires `pip install fonttools`) and
uploads them as `firmware-data/<version>/language-packs/<locale>-<id>.tar`, with a `.json` that has the size and CRC32 of the
archive (`Buildscripts/CDN/upload-remote-assets.py`). So each firmware finds exactly the packs it was built for.
Devices download a pack, or install `languages/<locale>.tar` from an SD card, when the language is picked in the Language
settings or the Setup app.
The firmware build only embeds the texts of the Setup app and the Wi-Fi password dialog, and the fonts of their characters,
so the Setup can be shown in the language before its pack is installed (`Buildscripts/language-setup.py`, no fonttools needed).
None of these are checked in.

## Adding a language

1. Copy an existing file to `Translations/<domain>/<locale>.po`, for each domain and translate the `msgstr` values.
2. Add the language to the table in `Tactility/Source/settings/Language.cpp`, to `LANGUAGES` in `Buildscripts/languages.py`
   and to `PACK_LANGUAGES` in `Tactility/Source/i18n/LanguagePack.cpp`. A language with a font also needs its source font in
   `Tactility/Fonts/` and `Translations/packs/<locale>/characters.txt`.
3. Build. Fuzzy (`#, fuzzy`) and empty entries are skipped.

## Extracting texts

`python Buildscripts/TactilitySDK/Tools/extract_texts.py <source-folder>... > messages.pot` lists every `tr()`/`trc()` text, as a template for a new `.po` file.

## Apps with their own translations

See the localisation page in the Tactility documentation: apps ship `translations/<locale>.po` files that `tt app build` compiles, and `tt app translations` makes the template.

## Translating a built-in app

Define the folder name and include the domain header before anything that includes `<localisation/tr.h>`:

```cpp
#define L10N_APP "display"
#include <Tactility/i18n/AppDomain.h>
```

The domain is opened on first use. Use `tr_noop("text")` for texts in constant tables and `tr(table[i])` where they are shown.

## English only firmware

`CONFIG_TT_LANGUAGE_SELECTION=n` (`Tactility/Kconfig`, set with `sdkconfig.CONFIG_TT_LANGUAGE_SELECTION=n` in `device.properties`) builds without the translations: `tr()` in the apps returns the English text as is, the Language settings app isn't registered and the setup starts at its welcome page. The language setting is not applied, so everything stays English. The simulator builds with the translations, or without them with `-DTT_SIM_LANGUAGE_SELECTION=OFF`.
