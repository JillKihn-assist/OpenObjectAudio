/* SPDX-License-Identifier: Apache-2.0 */
#ifndef OOA_LOADED_LIBRARY_H
#define OOA_LOADED_LIBRARY_H

#include <ooa/ooa.h>
#include <stddef.h>

/* The function table points into the loaded module. An imported ooa_get_api
   address can point at a linker stub in the host executable instead. */
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
static const char* ooa_loaded_library(const ooa_api_v1* api) {
    HMODULE module;
    WCHAR path[32768];
    static char utf8[3 * 32768];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)api->query_capability, &module))
        return NULL;
    const DWORD n = GetModuleFileNameW(module, path, 32768);
    if (!n || n >= 32768 || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, utf8, sizeof(utf8),
                                                 NULL, NULL))
        return NULL;
    return utf8;
}
#else
#include <dlfcn.h>
static const char* ooa_loaded_library(const ooa_api_v1* api) {
    Dl_info info;
    return dladdr((const void*)api->query_capability, &info) ? info.dli_fname : NULL;
}
#endif
#endif
