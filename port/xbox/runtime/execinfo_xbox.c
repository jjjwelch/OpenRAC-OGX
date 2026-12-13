/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * <execinfo.h> on the original Xbox (port/xbox/include/execinfo.h): no frames. */
#include <execinfo.h>
#include <stddef.h>

int backtrace(void** frames, int size) {
    (void)frames;
    (void)size;
    return 0;
}

char** backtrace_symbols(void* const* frames, int size) {
    (void)frames;
    (void)size;
    return NULL;
}

void backtrace_symbols_fd(void* const* frames, int size, int fd) {
    (void)frames;
    (void)size;
    (void)fd;
}

/* <dlfcn.h> on the original Xbox (port/xbox/include/dlfcn.h): no address is in a library. */
#include <dlfcn.h>

int dladdr(const void* address, Dl_info* info) {
    (void)address;
    if (info != NULL) {
        info->dli_fname = NULL;
        info->dli_fbase = NULL;
        info->dli_sname = NULL;
        info->dli_saddr = NULL;
    }
    return 0;
}
