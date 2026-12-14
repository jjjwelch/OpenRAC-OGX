/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Where the original Xbox build keeps the player's files, as every Xbox title does:
 *
 *   U: (E:\UDATA\<title id>)  the game's memory cards, as one save game named "Memory Card", which
 *                             the dashboard's memory manager lists (and can copy or delete) with
 *                             the title's name
 *   T: (E:\TDATA\<title id>)  settings, logs, crash reports and anything else the port keeps for
 *                             the title (program/options.cpp data_home, main.cpp)
 *
 * The XBE's entry (XapiTitleStartup) maps T: and U: for the title before main runs.
 */
#include <xtl.h>
#include <string.h>

#include "openrac/xbox_storage.h"

int openrac_xbox_cards_dir(char *out, unsigned size) {
    char path[MAX_PATH];
    DWORD result;

    /* The save game's folder (made when it is new), e.g. U:\0123456789AB\. */
    result = XCreateSaveGame("U:\\", L"Memory Card", OPEN_ALWAYS, 0, path, sizeof(path));
    if (result != ERROR_SUCCESS || strlen(path) + 1 > size) {
        /* No save game: the cards stay with the title's other files. */
        strncpy(out, "T:\\memcard", size);
        out[size - 1] = 0;
        return 0;
    }
    strncpy(out, path, size);
    out[size - 1] = 0;
    return 1;
}
