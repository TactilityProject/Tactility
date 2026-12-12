// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Finds the loaded app or kernel module binary whose code holds @a address.
 * It takes no lock, so the panic handler can call it.
 * @param[in] address an instruction address, e.g. from a callstack
 * @param[out] out_name the package id, or the file name of a binary that isn't in a package
 * @param[in] name_size the size of @a out_name, including the terminator
 * @param[out] out_offset the offset of @a address in the code of the binary, for symbolizing it with the unstripped ELF
 * @return true when the address is in the code of a loaded binary
 */
bool app_esp32_find_code_region(uintptr_t address, char* out_name, size_t name_size, uintptr_t* out_offset);

#ifdef __cplusplus
}
#endif
