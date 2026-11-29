#!/usr/bin/env python3
"""
Builds the language packs (see Buildscripts/languages.py) for publishing them on the CDN. The firmware downloads them, or
installs them from an SD card, see Tactility/Private/Tactility/i18n/LanguagePack.h.

Usage: language-pack.py <output-folder>

Writes to the output folder, per language, named by the id of the pack (see get_pack_id() of Buildscripts/languages.py), which
the firmware knows from its build:
- <locale>-<id>.tar: a <domain>.tlc catalog per domain, for a language with a font its TTF subset with the characters of
  Translations/packs/<locale>/characters.txt and of the translations, and pack.properties with the locale, the id and the format
- <locale>-<id>.json: the size and CRC32 of the archive, which the firmware reads to show the size and check the download
Buildscripts/CDN/upload-remote-assets.py uploads them to firmware-data/<version>/language-packs/.

Requires the fonttools package: pip install fonttools
"""
import io
import json
import os
import sys
import tarfile
import zlib

from fontTools import subset
from fontTools.ttLib import TTFont

from languages import LANGUAGES, PACK_FORMAT, build_catalog, find_catalogs, get_font_codepoints, get_pack_id, get_source_font


def subset_font(source_path: str, codepoints: set) -> bytes:
    font = TTFont(source_path, recalcTimestamp=False)
    available = set(font.getBestCmap().keys())
    missing = sorted(codepoint for codepoint in codepoints if codepoint not in available and codepoint > 0x7F)
    if missing:
        print(f"Warning: the font lacks {len(missing)} characters: {''.join(chr(codepoint) for codepoint in missing[:40])}")
    options = subset.Options()
    options.layout_features = []
    options.drop_tables += ["GSUB", "GPOS", "GDEF"]
    options.hinting = False
    options.notdef_outline = True
    subsetter = subset.Subsetter(options)
    subsetter.populate(unicodes=sorted(codepoints & available))
    subsetter.subset(font)
    output = io.BytesIO()
    font.save(output)
    return output.getvalue()


def make_tar(files: dict) -> bytes:
    """The files in name order, without times or owners, so the same files make the same archive"""
    output = io.BytesIO()
    with tarfile.open(fileobj=output, mode="w", format=tarfile.USTAR_FORMAT) as archive:
        for name in sorted(files):
            info = tarfile.TarInfo(name)
            info.size = len(files[name])
            info.mode = 0o644
            info.mtime = 0
            archive.addfile(info, io.BytesIO(files[name]))
    return output.getvalue()


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(1)
    output_folder = sys.argv[1]
    os.makedirs(output_folder, exist_ok=True)
    for locale, language in LANGUAGES.items():
        pack_id = get_pack_id(locale)
        catalogs = find_catalogs(locale)
        files = {f"{domain}.tlc": build_catalog(entries) for domain, entries in catalogs.items()}
        if "font" in language:
            files[language["font"]] = subset_font(get_source_font(locale), get_font_codepoints(locale, catalogs))
        files["pack.properties"] = f"locale={locale}\npack_id={pack_id}\npack_format={PACK_FORMAT}\n".encode("utf-8")
        data = make_tar(files)
        name = f"{locale}-{pack_id}"
        with open(os.path.join(output_folder, f"{name}.tar"), "wb") as file:
            file.write(data)
        with open(os.path.join(output_folder, f"{name}.json"), "w", encoding="utf-8") as file:
            json.dump({"size": len(data), "crc32": f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"}, file, sort_keys=True)
            file.write("\n")
        print(f"Generated {name}.tar ({len(data) // 1024} KB)")


if __name__ == "__main__":
    main()
