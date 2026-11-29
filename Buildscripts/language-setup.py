#!/usr/bin/env python3
"""
Writes the parts of the language packs (see Buildscripts/languages.py) that the firmware embeds, so the Setup app can be shown
in a language before its pack is installed. Runs during the firmware build: it only needs Python, no fontTools.

Usage: language-setup.py <output-folder>

Writes <output-folder>/languages/, which generate-assets.py embeds as an overlay of Data/system:
- <locale>.properties: the id of the pack, which names it on the CDN ("pack_id"), the format of the packs that the firmware
  can use ("pack_format"), the file name of the font in the pack ("font"), its approximate number of characters ("glyphs"),
  whether the large text has a font of its own ("large_font"), the smallest pixel size of the font ("min_font_size"), the characters of the Setup texts that the system fonts
  don't have ("setup_characters") and a version of those characters and their source font ("setup_version").
  Buildscripts/generate-fonts.py makes the Setup fonts of those characters from the source font.
- <locale>/<domain>.tlc: the catalogs of the Setup app and of the Wi-Fi password dialog, with the shared texts that they show.
Output files are only rewritten when their content changes, to avoid needless recompiles.
"""
import os
import sys
import zlib

from languages import LANGUAGES, PACK_FORMAT, build_catalog, build_setup_catalogs, find_catalogs, get_font_codepoints, get_pack_id, get_setup_characters, get_source_font


def write_if_changed(path: str, data: bytes):
    if os.path.exists(path):
        with open(path, "rb") as file:
            if file.read() == data:
                return
    with open(path, "wb") as file:
        file.write(data)


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(1)
    languages_folder = os.path.join(sys.argv[1], "languages")
    os.makedirs(languages_folder, exist_ok=True)
    for locale, language in LANGUAGES.items():
        catalogs = find_catalogs(locale)
        setup_catalogs = build_setup_catalogs(locale, catalogs)
        setup_folder = os.path.join(languages_folder, locale)
        os.makedirs(setup_folder, exist_ok=True)
        for domain, entries in setup_catalogs.items():
            write_if_changed(os.path.join(setup_folder, f"{domain}.tlc"), build_catalog(entries))

        setup_characters = get_setup_characters(locale, setup_catalogs)
        lines = [f"pack_id={get_pack_id(locale)}", f"pack_format={PACK_FORMAT}"]
        if "font" in language:
            with open(get_source_font(locale), "rb") as file:
                font_crc = zlib.crc32(file.read())
            setup_version = zlib.crc32(setup_characters.encode("utf-8"), font_crc) & 0xFFFFFFFF
            lines += [
                f"font={language['font']}",
                f"glyphs={len(get_font_codepoints(locale, catalogs))}",
                f"large_font={'true' if language['large_font'] else 'false'}",
                f"min_font_size={language.get('min_font_size', 0)}",
                f"setup_characters={setup_characters}",
                f"setup_version={setup_version:08x}",
            ]
        elif setup_characters:
            print(f"ERROR: the Setup texts of {locale} have characters that the system fonts don't have: {setup_characters}")
            sys.exit(1)
        write_if_changed(os.path.join(languages_folder, f"{locale}.properties"), "".join(f"{line}\n" for line in lines).encode("utf-8"))


if __name__ == "__main__":
    main()
