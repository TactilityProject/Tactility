"""
The languages other than English, which are language packs (see Tactility/Private/Tactility/i18n/LanguagePack.h), and the
helpers that Buildscripts/language-setup.py (firmware build) and Buildscripts/language-pack.py (publishing) share.

A language whose characters the system fonts don't have has a font: its source is a static Regular TTF in Tactility/Fonts/.
The Noto Sans SC/TC sources are the Google Fonts variable fonts (ofl/notosanssc, ofl/notosanstc) instanced at weight 400
with fontTools.varLib.instancer, as the firmware's rasterizer can't apply font variations.
"""
import json
import os
import sys
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "Buildscripts", "TactilitySDK", "Tools"))
from po2tlc import build_catalog, parse_po  # noqa: E402

TRANSLATIONS = os.path.join(ROOT, "Translations")
PACKS = os.path.join(TRANSLATIONS, "packs")
FONTS = os.path.join(ROOT, "Tactility", "Fonts")

# The catalogs that are embedded for the Setup app, with the texts of the shared "tactility" catalog that they show
SETUP_CATALOGS = {
    "setup": [
        "Approximate", "Cancel", "Continue", "Disabled", "Enabled", "Language", "No networks found.", "OK", "Precise", "Retry",
        "Language pack", "{} needs a language pack. Download it?", "Downloading...", "Preparing fonts...",
        "The language pack could not be downloaded.", "The downloaded language pack is damaged.",
        "Not enough storage: {} MB is needed and {} MB is free.", "The fonts of the language could not be prepared.",
    ],
    "wificonnect": ["Cancel", "Connect", "OK"],
    # The notification of the language pack service, which is shown while the pack is missing or outdated
    "languagepack": [
        "{} language pack", "Connect to Wi-Fi to download the language pack.", "Downloading the language pack: {}%",
        "Preparing fonts...", "The language pack is updated. Tap to restart.",
        "The language pack could not be downloaded. Tap to retry.", "Not enough storage: {} MB is needed and {} MB is free.",
    ],
}

# Changes the id of every pack: bump it when what's in a pack or how it's made changes, e.g. the layout of the archive.
# A firmware keeps using an installed pack of an older id until the new one is installed, unless the format differs.
PACK_FORMAT = 1

# CJK symbols and punctuation, full-width forms
CJK_RANGES = [(0x3000, 0x303F), (0xFF01, 0xFF5E)]

# Characters above this are not in the system text font
SYSTEM_FONT_LAST_CHARACTER = 0x2E7F

# Per locale: the name of the language in that language, and for a language whose characters the system fonts don't have,
# the name of the font in the pack, its source, whether the large text has a font of its own and the smallest pixel size of the font
LANGUAGES = {
    "de-DE": {"name": "Deutsch"},
    "es-ES": {"name": "Español"},
    "fr-FR": {"name": "Français"},
    "nl-NL": {"name": "Nederlands"},
    "pl-PL": {"name": "Polski"},
    "pt-BR": {"name": "Português (Brasil)"},
    "zh-CN": {
        "name": "简体中文",
        "font": "NotoSansSC.ttf",
        "source": "NotoSansSC-Regular.ttf",
        "ranges": CJK_RANGES,
        # The fonts take a lot of memory: the large text uses the font of the default size
        "large_font": False,
        # The characters aren't legible at a smaller pixel size
        "min_font_size": 14,
    },
    "zh-TW": {
        "name": "繁體中文",
        "font": "NotoSansTC.ttf",
        "source": "NotoSansTC-Regular.ttf",
        "ranges": CJK_RANGES,
        "large_font": False,
        "min_font_size": 14,
    },
    "ja-JP": {
        "name": "日本語",
        "font": "NotoSansJP.ttf",
        "source": "NotoSansJP-Regular.ttf",
        # And the half-width katakana
        "ranges": CJK_RANGES + [(0xFF61, 0xFF9F)],
        "large_font": False,
        "min_font_size": 14,
    },
    "ko-KR": {
        "name": "한국어",
        "font": "NotoSansKR.ttf",
        "source": "NotoSansKR-Regular.ttf",
        "ranges": CJK_RANGES,
        "large_font": False,
        "min_font_size": 14,
    },
    "tr-TR": {
        "name": "Türkçe",
        "font": "NotoSansTR.ttf",
        "source": "NotoSansTR-Regular.ttf",
        "ranges": [],
        "large_font": False,
        "min_font_size": 14,
    },
}


def get_source_font(locale: str) -> str:
    return os.path.join(FONTS, LANGUAGES[locale]["source"])


def find_catalogs(locale: str) -> dict:
    """@return the parsed catalog of each domain that has one for the locale"""
    catalogs = {}
    for domain in sorted(os.listdir(TRANSLATIONS)):
        path = os.path.join(TRANSLATIONS, domain, f"{locale}.po")
        if os.path.isfile(path):
            catalogs[domain] = parse_po(path)
    if "tactility" not in catalogs:
        print(f"ERROR: {locale} has no Translations/tactility/{locale}.po")
        sys.exit(1)
    return catalogs


def read_characters(path: str) -> set:
    codepoints = set()
    with open(path, "r", encoding="utf-8") as file:
        for line in file:
            if line.startswith("#"):
                continue
            codepoints.update(ord(character) for character in line.strip())
    return codepoints


def get_font_codepoints(locale: str, catalogs: dict) -> set:
    """@return the characters that the font of the pack has: the list of the language and every character of its texts"""
    language = LANGUAGES[locale]
    codepoints = read_characters(os.path.join(PACKS, locale, "characters.txt"))
    codepoints.update(ord(character) for character in language["name"])
    for first, last in language["ranges"]:
        codepoints.update(range(first, last + 1))
    for entries in catalogs.values():
        for value in entries.values():
            codepoints.update(ord(character) for character in value)
    return codepoints


def build_setup_catalogs(locale: str, catalogs: dict) -> dict:
    """@return the catalog of each Setup domain, with the shared texts that it shows"""
    shared = catalogs["tactility"]
    result = {}
    for domain, shared_texts in SETUP_CATALOGS.items():
        entries = dict(catalogs.get(domain, {}))
        for text in shared_texts:
            if text not in shared:
                print(f"ERROR: {locale} has no translation of \"{text}\"")
                sys.exit(1)
            entries.setdefault(text, shared[text])
        result[domain] = entries
    return result


def get_pack_id(locale: str) -> str:
    """
    @return the id of the pack: the CRC32 of everything it's made from, so the firmware build (which has no fontTools) and the
    publish pipeline (which makes the pack) know it alike. The pack is published as <locale>-<id>.tar.
    """
    crc = zlib.crc32(f"{PACK_FORMAT}\n{locale}\n{json.dumps(LANGUAGES[locale], sort_keys=True)}\n".encode("utf-8"))
    for domain in sorted(os.listdir(TRANSLATIONS)):
        path = os.path.join(TRANSLATIONS, domain, f"{locale}.po")
        if os.path.isfile(path):
            crc = zlib.crc32(domain.encode("utf-8"), crc)
            with open(path, "rb") as file:
                crc = zlib.crc32(file.read(), crc)
    if "font" in LANGUAGES[locale]:
        for path in (os.path.join(PACKS, locale, "characters.txt"), get_source_font(locale)):
            with open(path, "rb") as file:
                crc = zlib.crc32(file.read(), crc)
    return f"{crc & 0xFFFFFFFF:08x}"


def get_setup_characters(locale: str, setup_catalogs: dict) -> str:
    """@return the characters of the Setup texts and the name of the language that the system fonts don't have"""
    characters = set(LANGUAGES[locale]["name"])
    for entries in setup_catalogs.values():
        for value in entries.values():
            characters.update(value)
    return "".join(sorted(character for character in characters if ord(character) > SYSTEM_FONT_LAST_CHARACTER))
