// SPDX-License-Identifier: Apache-2.0
#pragma once

// miniz.h includes this file before anything else. Upstream generates it with CMake's
// GenerateExportHeader. This version also holds the build options, so that the module and the
// apps built against the SDK see the same API.

// No file, time and ZIP archive functions
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ARCHIVE_WRITING_APIS
// Keeps the zlib API under its mz_ names: no macros such as "compress" and "crc32"
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES

#define MINIZ_EXPORT
