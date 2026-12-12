// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/error.h>

#include <cstddef>
#include <cstdint>

error_t code_regions_construct();

void code_regions_destruct();

/** Regions that don't fit are not tracked, so crashes in them aren't attributed */
void code_regions_add(uintptr_t start, size_t size, const char* binary_path);

void code_regions_remove(uintptr_t start);
