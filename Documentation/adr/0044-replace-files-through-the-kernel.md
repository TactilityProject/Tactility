# 0044. Files are replaced through the kernel

- Status: Proposed
- Date: 2026-12-25

## Context

Opening an existing file with `fopen(path, "w")` empties it first. A reset, a full disk or a write error after that loses the old contents.

Writing to a temporary file and renaming it is the usual solution, but FAT can't rename a file over an existing one. The old file must be moved away first, so a reset between the two renames leaves no file under its own name. Modules that solved this did so in their own way, each with other gaps.

A second problem made this worse: code that couldn't read a file treated it as missing, and then created a new one. That replaced identities, keys and settings after a temporary read error.

Alternatives considered:

- A file system with atomic replacement, such as LittleFS, for the internal partition. SD cards and USB mass storage still need FAT.
- Two copies with a version number or checksum. It needs a format for every file, and users and tools couldn't edit properties files anymore.

## Decision

- Files whose old contents matter are written with `file_write_binary()`, or written in parts under another name and moved into place with `file_replace()` (`<tactility/filesystem/file.h>`).
- The kernel keeps the old file as `<path>.tt_old` during the replacement. Readers call `file_replace_recover()` before they open the file, which restores it when needed. `file_replace_recover_directory()` does this before a directory is listed, and `file_replace_remove()` deletes a file together with its old copy.
- `properties_file` and `Preferences` do this themselves.
- Only `ERROR_NOT_FOUND` means that a file doesn't exist. After any other error, the file isn't created, replaced or removed, and the caller reports the error.
- A file that can be read but has invalid contents is kept as `<path>.bad` before it is replaced, when it holds something that can't be made again, such as an identity.

Caches, logs, downloads and other files that can be made again are exempt.

## Consequences

- A reset or a full disk leaves either the old or the new contents.
- A replacement needs free space for both versions of the file.
- A service whose identity or keys can't be read reports an error instead of starting with new ones. It stays in that state until the file can be read or is removed.
- A reader that skips the recovery sees a missing file after a reset at the wrong moment.
- Replacements take a lock that all files share, so they run one at a time.
