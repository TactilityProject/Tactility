# 0012. Gettext-style translations

- Status: Accepted
- Date: 2026-12-01

## Context

Apps need translations without extra tooling or generated code.

## Decision

User-visible text uses `tr("English text")` from `<localisation/tr.h>`. The English text is the key. The PO files in `Translations/` are installed on devices as language packs. The firmware only embeds the texts of the Setup app and the Wi-Fi password dialog (see `Translations/README.md`).

## Consequences

- Apps need no codegen and PO files are standard tooling.
- Changing an English string invalidates its translations.
