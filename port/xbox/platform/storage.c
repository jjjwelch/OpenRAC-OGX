/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Where the original Xbox build keeps the player's files, as every Xbox title does:
 *
 *   U: (E:\UDATA\<title id>)  the player's saves, each a save game of its own ("Save 1" to
 *                             "Save 5", with its own picture), which the dashboard lists and can
 *                             copy or delete one by one
 *   T: (E:\TDATA\<title id>)  settings, logs, crash reports and anything else the port keeps for
 *                             the title (program/options.cpp data_home, main.cpp), and the game's
 *                             own save folder (T:\memcard)
 *
 * The game knows one folder on a memory card: its icon files and save0.bin to save4.bin, all of them
 * there from the start, an empty slot being a file with no game in it. It takes the folder for a
 * broken one unless every file is there. So that folder stays whole in T:, its five slots empty, and
 * a slot that holds a player's game is a save game in U: instead, which the card library
 * (game/common/lib/mc.c) opens in the empty one's place.
 *
 * What the game writes to a slot is gathered in memory and put in place at the close, and only when
 * it is a whole game the game itself would load (rac1_save.h): beside the save first, then in its
 * place. Power lost at any moment leaves the save before it or the new one (tidy_slot). The game
 * empties a slot as a new game begins in it; the save it held stays until the new game is saved.
 *
 * Builds up to boot130 kept the whole folder as one save game, "Memory Card": take_old_card moves its
 * saves to their own, once, and keeps a copy of all of it in T:\memcard_before.
 *
 * The XBE's entry (XapiTitleStartup) maps T: and U: for the title before main runs.
 */
#include <xtl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/games/rac1_save.h"
#include "openrac/xbox_storage.h"
#include "openrac/xbox_settings.h"
#include "openrac/xbox_wide.h"

void openrac_xbox_console_line(const char *text, size_t length); /* console.c */
void openrac_xbox_log_info(const char *text);                    /* xbox_main.cpp */

/* xbox/tools/make_save_images.py: one XPR0 picture a slot, or none (then the title's shows). */
extern const unsigned openrac_xbox_save_image_bytes;
extern const unsigned char *const openrac_xbox_save_images[OPENRAC_XBOX_SAVE_SLOTS];

#define SLOTS OPENRAC_XBOX_SAVE_SLOTS
#define SAVE_BYTES OPENRAC_RAC1_SAVE_BYTES
#define LEVEL_AT 24 /* the level's word: past the two sizes, the game part's head and its block's */
#define GAME_FOLDER "T:\\memcard"

static struct {
    char dir[64];  /* its save game's folder with a separator at the end, "" when it has none */
    char file[80]; /* the save in it */
    int emptied;   /* the game has emptied the slot since: the save waits for the next */
} g_slots[SLOTS];
static int g_separate; /* The slots are save games of their own; 0: the old single one. */
static int g_logging;  /* The port's log is open. */

/* Said before the log is open: on the screen at once, and in the log when the game first asks for a save. */
static char g_early[4][200];
static int g_early_count;

static void say(const char *text) {
    if (g_logging) {
        openrac_xbox_log_info(text);
        return;
    }
    openrac_xbox_console_line(text, strlen(text));
    if (g_early_count < 4) {
        strncpy(g_early[g_early_count], text, sizeof g_early[0] - 1);
        ++g_early_count;
    }
}

static int file_size(const char *path, DWORD *size) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return 0;
    *size = a.nFileSizeLow;
    return 1;
}

static int is_folder(const char *path) {
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

/* The whole file in memory the caller frees (one byte at least), or NULL. */
static uint8_t *read_file(const char *path, DWORD *size) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    uint8_t *bytes = NULL;
    DWORD got = 0;
    if (f == INVALID_HANDLE_VALUE)
        return NULL;
    *size = GetFileSize(f, NULL);
    if (*size != 0xFFFFFFFF && (bytes = (uint8_t *)malloc(*size + 1)) != NULL
        && (!ReadFile(f, bytes, *size, &got, NULL) || got != *size)) {
        free(bytes);
        bytes = NULL;
    }
    CloseHandle(f);
    return bytes;
}

/* Written to the disk itself before it returns; what could not be written whole does not stay. */
static int write_file(const char *path, const void *bytes, DWORD size) {
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD put = 0;
    int ok;
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    ok = WriteFile(f, bytes, size, &put, NULL) && put == size && FlushFileBuffers(f);
    CloseHandle(f);
    if (!ok)
        DeleteFileA(path);
    return ok;
}

static int same_file(const char *path, const void *bytes, DWORD size);

/* A new file in T:, whole as soon as it is there: written elsewhere first. */
static int place_file(const char *path, const void *bytes, DWORD size) {
    static const char part[] = "T:\\memcard_part";
    if (!write_file(part, bytes, size) || !same_file(part, bytes, size))
        return 0;
    DeleteFileA(path);
    return MoveFileA(part, path);
}

static int same_file(const char *path, const void *bytes, DWORD size) {
    DWORD there = 0;
    uint8_t *b = read_file(path, &there);
    const int same = b != NULL && there == size && memcmp(b, bytes, size) == 0;
    free(b);
    return same;
}

/* A player's game: a save's size and sizes, every part's checksum right, a level of the game's. Not the
 * stricter check of saves from elsewhere (openrac_rac1_save_check): what the game writes is never refused
 * for a value that check does not expect. */
static int real_save(const uint8_t *bytes, DWORD size) {
    DWORD at = 8;
    int32_t level, sizes[2];
    if (size != SAVE_BYTES)
        return 0;
    memcpy(sizes, bytes, sizeof sizes);
    if (sizes[0] != (int32_t)OPENRAC_RAC1_SAVE_GAME_BYTES || sizes[1] != (int32_t)OPENRAC_RAC1_SAVE_LEVEL_BYTES)
        return 0;
    while (at < SAVE_BYTES) {
        const DWORD part = at == 8 ? OPENRAC_RAC1_SAVE_GAME_BYTES : OPENRAC_RAC1_SAVE_LEVEL_BYTES;
        uint32_t head[2];
        memcpy(head, bytes + at, sizeof head);
        if (head[0] != part - 8 || head[1] != openrac_rac1_save_checksum(bytes + at + 8, part - 8))
            return 0;
        at += part;
    }
    memcpy(&level, bytes + LEVEL_AT, sizeof level);
    return level >= 0 && level < (int32_t)OPENRAC_RAC1_SAVE_LEVELS;
}

/* An empty slot of the game's: a save in every way but its level, which is -1. */
static int empty_slot(const uint8_t *bytes, DWORD size) {
    int32_t level;
    if (size != SAVE_BYTES || openrac_rac1_save_check(bytes, size) != OPENRAC_RAC1_SAVE_RANGE)
        return 0;
    memcpy(&level, bytes + LEVEL_AT, sizeof level);
    return level == -1;
}

/* An empty slot as the game writes one: every block there and zero but these few, its level -1. For a card
 * with a game in every slot, and for a console that has the saves without the game's folder. */
static void make_empty(uint8_t *save) {
    static const struct {
        int32_t id, value;
    } set[] = {{0, -1}, {19, 4}, {22, 1}, {25, 1}, {26, 1}, {27, 1}, {28, 1}, {29, 1}, {34, 1}, {35, 0x2CC},
               {36, 0x400}, {1011, 1}};
    const uint32_t sizes[2] = {OPENRAC_RAC1_SAVE_GAME_BYTES, OPENRAC_RAC1_SAVE_LEVEL_BYTES};
    uint32_t at = 8, part, k, i;
    memset(save, 0, SAVE_BYTES);
    memcpy(save, sizes, sizeof sizes);
    for (part = 0; part <= OPENRAC_RAC1_SAVE_LEVELS; ++part) {
        const openrac_rac1_save_block *b = part ? openrac_rac1_save_level_blocks : openrac_rac1_save_game_blocks;
        const uint32_t blocks = part ? OPENRAC_RAC1_SAVE_LEVEL_BLOCKS : OPENRAC_RAC1_SAVE_GAME_BLOCKS;
        const uint32_t bytes = sizes[part != 0], end[2] = {0xFFFFFFFFu, 0};
        uint32_t head[2], to = at + 8;
        for (k = 0; k < blocks; ++k) {
            memcpy(save + to, &b[k], 8);
            if (!part) {
                for (i = 0; i < sizeof set / sizeof *set; ++i)
                    if (set[i].id == b[k].id)
                        memcpy(save + to + 8, &set[i].value, b[k].size < 4 ? (size_t)b[k].size : 4);
                if (b[k].id == 12)
                    memset(save + to + 8, 0xFF, (size_t)b[k].size);
            }
            to += 8 + (((uint32_t)b[k].size + 3) & ~3u);
        }
        memcpy(save + to, end, sizeof end);
        head[0] = bytes - 8;
        head[1] = openrac_rac1_save_checksum(save + at + 8, bytes - 8);
        memcpy(save + at, head, sizeof head);
        at += bytes;
    }
}

/* Which slot a card's file is, by its name (save0.bin to save4.bin); -1 for any other. */
static int slot_of(const char *name) {
    if (strlen(name) != 9 || _strnicmp(name, "save", 4) != 0 || _stricmp(name + 5, ".bin") != 0 || name[4] < '0'
        || name[4] >= '0' + SLOTS)
        return -1;
    return name[4] - '0';
}

static void slot_name(int slot, WCHAR name[16]) {
    static const WCHAR save[] = L"Save ";
    int i;
    for (i = 0; save[i]; ++i)
        name[i] = save[i];
    name[i++] = (WCHAR)('1' + slot);
    name[i] = 0;
}

/* The folder XCreateSaveGame gives a name: its hash, twelve digits. For a folder whose own name file was
 * not written (power lost as it was made), which XCreateSaveGame refuses from then on. */
static void folder_of_name(const WCHAR *name, char *out) {
    uint64_t hash = 0;
    int i;
    for (; *name; ++name)
        hash = ((hash << 16) + *name) % 0xFFFFFFFFFFC5ull;
    strcpy(out, "U:\\");
    for (i = 11; i >= 0; --i, hash >>= 4)
        out[3 + i] = "0123456789ABCDEF"[hash & 15];
    out[15] = 0;
}

/* The slot's save game's folder, made when `make` and it has none. */
static int slot_folder(int slot, int make, char dir[64]) {
    WCHAR name[16];
    char path[MAX_PATH];
    slot_name(slot, name);
    if (XCreateSaveGame("U:\\", name, make ? OPEN_ALWAYS : OPEN_EXISTING, 0, path, sizeof path) != ERROR_SUCCESS) {
        char bare[16];
        if (!make)
            return 0;
        /* A folder with no name of its own: nothing but a beginning (RemoveDirectory takes only an empty one). */
        folder_of_name(name, bare);
        _snprintf(path, sizeof path, "%s\\SaveMeta.xbx", bare);
        DeleteFileA(path);
        RemoveDirectoryA(bare);
        if (XCreateSaveGame("U:\\", name, OPEN_ALWAYS, 0, path, sizeof path) != ERROR_SUCCESS)
            return 0;
    }
    if (strlen(path) >= 64)
        return 0;
    strcpy(dir, path);
    return 1;
}

static void slot_is(int slot, const char *dir) {
    strcpy(g_slots[slot].dir, dir);
    g_slots[slot].file[0] = 0;
    if (dir[0])
        _snprintf(g_slots[slot].file, sizeof g_slots[slot].file, "%ssave%d.bin", dir, slot);
}

/* The slot's save game as the last run (or the dashboard, or its loss of power) left it. */
static void tidy_slot(int slot) {
    char dir[64], fresh[80];
    DWORD size;
    slot_is(slot, "");
    if (!slot_folder(slot, 0, dir))
        return;
    slot_is(slot, dir);
    _snprintf(fresh, sizeof fresh, "%ssave.new", dir);
    if (!file_size(g_slots[slot].file, &size)) {
        /* Stopped between the old save's going and the new one's taking its place: the new one is whole. */
        uint8_t *b = read_file(fresh, &size);
        const int whole = b != NULL && real_save(b, size);
        free(b);
        if (!whole || !MoveFileA(fresh, g_slots[slot].file)) {
            /* A save game with no save in it: as if it was never made. */
            WCHAR name[16];
            if (!whole) {
                slot_name(slot, name);
                XDeleteSaveGame("U:\\", name);
            }
            slot_is(slot, "");
        }
        return;
    }
    DeleteFileA(fresh);
}

/* Puts a player's game in the slot's save game; the one before it stays until this one is on the disk. */
static int put_save(int slot, const void *bytes, DWORD size) {
    char dir[64], fresh[80], image[80], file[80];
    DWORD there = 0;
    int made = g_slots[slot].dir[0] == 0;
    if (!slot_folder(slot, 1, dir))
        return 0;
    _snprintf(fresh, sizeof fresh, "%ssave.new", dir);
    _snprintf(image, sizeof image, "%sSaveImage.xbx", dir);
    _snprintf(file, sizeof file, "%ssave%d.bin", dir, slot);
    if (!write_file(fresh, bytes, size)) {
        if (made) {
            WCHAR name[16];
            slot_name(slot, name);
            XDeleteSaveGame("U:\\", name);
        }
        return 0;
    }
    DeleteFileA(file);
    if (!MoveFileA(fresh, file))
        return 0;
    if (openrac_xbox_save_images[slot] && (!file_size(image, &there) || there != openrac_xbox_save_image_bytes))
        write_file(image, openrac_xbox_save_images[slot], openrac_xbox_save_image_bytes);
    slot_is(slot, dir);
    return 1;
}

/* ---- The single save game of the builds before ---- */

typedef int (*each_file)(const char *folder, const char *name, int is_dir, void *data);

/* Calls `each` with every name in `folder`; 0 when one call does. */
static int for_each(const char *folder, each_file each, void *data) {
    char query[MAX_PATH];
    WIN32_FIND_DATAA found;
    HANDLE h;
    int ok = 1;
    _snprintf(query, sizeof query, "%s\\*", folder);
    h = FindFirstFileA(query, &found);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_NO_MORE_FILES;
    do {
        if (strcmp(found.cFileName, ".") != 0 && strcmp(found.cFileName, "..") != 0)
            ok = each(folder, found.cFileName, (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, data);
    } while (ok && FindNextFileA(h, &found));
    FindClose(h);
    return ok;
}

/* Copies a file or a folder and all in it into the folder `data`, each file read back. */
static int copy_all(const char *folder, const char *name, int is_dir, void *data) {
    char from[MAX_PATH], to[MAX_PATH];
    uint8_t *bytes;
    DWORD size;
    int ok;
    if (_snprintf(from, sizeof from, "%s\\%s", folder, name) < 0
        || _snprintf(to, sizeof to, "%s\\%s", (const char *)data, name) < 0)
        return 0;
    if (is_dir) {
        CreateDirectoryA(to, NULL);
        return is_folder(to) && for_each(from, copy_all, to);
    }
    bytes = read_file(from, &size);
    ok = bytes != NULL && (same_file(to, bytes, size) || (write_file(to, bytes, size) && same_file(to, bytes, size)));
    free(bytes);
    return ok;
}

/* The first empty slot found in a game's folder, for the slots whose games move out. */
static int find_empty(const char *folder, const char *name, int is_dir, void *data) {
    char path[MAX_PATH];
    uint8_t *bytes;
    DWORD size;
    if (is_dir || slot_of(name) < 0 || _snprintf(path, sizeof path, "%s\\%s", folder, name) < 0)
        return 1;
    bytes = read_file(path, &size);
    if (bytes != NULL && empty_slot(bytes, size))
        memcpy(data, bytes, SAVE_BYTES);
    free(bytes);
    return 1;
}

typedef struct {
    const char *to;   /* the same folder under T:\memcard */
    uint8_t *empty;   /* an empty slot's bytes, its first word 0 when none was found */
    int moved, stayed; /* the slots moved to a save game; those whose slot had one already */
} Move;

/* One file of the game's folder: a player's game to its own save game, everything else to T:\memcard. */
static int move_file(const char *folder, const char *name, int is_dir, void *data) {
    Move *m = (Move *)data;
    char from[MAX_PATH], to[MAX_PATH];
    uint8_t *bytes, *moving;
    DWORD size, there;
    int ok, slot = slot_of(name);
    if (is_dir)
        return 1; /* the game makes none in its folder; the copy in T:\memcard_before has it */
    if (_snprintf(from, sizeof from, "%s\\%s", folder, name) < 0 || _snprintf(to, sizeof to, "%s\\%s", m->to, name) < 0)
        return 0;
    bytes = read_file(from, &size);
    if (bytes == NULL)
        return 0;
    if (slot >= 0 && real_save(bytes, size)) {
        if (g_slots[slot].dir[0] && !same_file(g_slots[slot].file, bytes, size)) {
            ++m->stayed;
        } else {
            if (!g_slots[slot].dir[0] && !put_save(slot, bytes, size)) {
                free(bytes);
                return 0;
            }
            if (!same_file(g_slots[slot].file, bytes, size)) {
                free(bytes);
                return 0;
            }
            ++m->moved;
        }
        /* The slot it leaves in the game's folder is an empty one. */
        moving = (uint8_t *)malloc(size);
        if (!moving) {
            free(bytes);
            return 0;
        }
        memcpy(moving, bytes, size);
        if (*(const uint32_t *)m->empty)
            memcpy(bytes, m->empty, SAVE_BYTES);
        else
            make_empty(bytes);
        /* Something there already: only this very game (saved with no U: to use) makes way for the empty slot. */
        if (file_size(to, &there) && !same_file(to, moving, size)) {
            free(moving);
            free(bytes);
            return 1;
        }
        free(moving);
    } else if (file_size(to, &there)) {
        free(bytes);
        return 1;
    }
    ok = place_file(to, bytes, size);
    free(bytes);
    return ok;
}

/* One game's folder on a card. */
static int move_folder(const char *card, const char *name, int is_dir, void *data) {
    Move *m = (Move *)data;
    char from[MAX_PATH], to[MAX_PATH];
    if (!is_dir || name[0] == '.')
        return 1;
    if (_snprintf(from, sizeof from, "%s\\%s", card, name) < 0 || _snprintf(to, sizeof to, GAME_FOLDER "\\%s", name) < 0)
        return 0;
    CreateDirectoryA(to, NULL);
    if (!is_folder(to))
        return 0;
    m->to = to;
    for_each(from, find_empty, m->empty);
    return for_each(from, move_file, m);
}

/* Deletes what is left of the old save game when the power went as it was deleted: each file only if its
 * very copy is in the folder `data`, which was whole before the deleting began. */
static int clear_file(const char *folder, const char *name, int is_dir, void *data) {
    char at[MAX_PATH], copy[MAX_PATH];
    uint8_t *bytes;
    DWORD size;
    if (_snprintf(at, sizeof at, "%s\\%s", folder, name) < 0
        || _snprintf(copy, sizeof copy, "%s\\%s", (const char *)data, name) < 0)
        return 1;
    if (is_dir) {
        for_each(at, clear_file, copy);
        RemoveDirectoryA(at); /* only when it is empty */
        return 1;
    }
    bytes = read_file(at, &size);
    if (bytes != NULL && same_file(copy, bytes, size))
        DeleteFileA(at);
    free(bytes);
    return 1;
}

static void clear_rest(void) {
    char card[16], kept[32], whole[48];
    DWORD size;
    int i;
    folder_of_name(L"Memory Card", card);
    for (i = 9; i >= 1 && is_folder(card); --i) {
        if (i == 1)
            strcpy(kept, "T:\\memcard_before");
        else
            _snprintf(kept, sizeof kept, "T:\\memcard_before%d", i);
        _snprintf(whole, sizeof whole, "%s\\whole", kept);
        if (file_size(whole, &size)) {
            for_each(card, clear_file, kept);
            RemoveDirectoryA(card);
        }
    }
}

/* Moves the saves of a "Memory Card" save game to their own; the old one goes only when every one
 * of them has been read back from its new place and all of it from its copy. */
static int take_old_card(void) {
    char card[MAX_PATH], kept[32], line[160];
    size_t n;
    Move m;
    int ok, i;
    if (XCreateSaveGame("U:\\", L"Memory Card", OPEN_EXISTING, 0, card, sizeof card) != ERROR_SUCCESS) {
        clear_rest();
        return 1;
    }
    n = strlen(card);
    if (n && card[n - 1] == '\\')
        card[n - 1] = 0;
    memset(&m, 0, sizeof m);
    m.empty = (uint8_t *)calloc(1, SAVE_BYTES);
    if (!m.empty)
        return 0;
    /* A copy of the whole of it, in a folder of its own (another run's, stopped half way, is taken up). */
    strcpy(kept, "T:\\memcard_before");
    for (i = 2; i < 10; ++i) {
        char whole[48];
        DWORD size;
        _snprintf(whole, sizeof whole, "%s\\whole", kept);
        if (!file_size(whole, &size))
            break;
        _snprintf(kept, sizeof kept, "T:\\memcard_before%d", i);
    }
    CreateDirectoryA(kept, NULL);
    CreateDirectoryA(GAME_FOLDER, NULL);
    ok = is_folder(kept) && is_folder(GAME_FOLDER) && for_each(card, copy_all, kept) && for_each(card, move_folder, &m);
    free(m.empty);
    if (ok) {
        char whole[48];
        _snprintf(whole, sizeof whole, "%s\\whole", kept);
        ok = write_file(whole, "1", 1) && XDeleteSaveGame("U:\\", L"Memory Card") == ERROR_SUCCESS;
    }
    _snprintf(line, sizeof line,
              ok ? "openrac-xbox: the single save game's %d saves moved to their own (%d already had one); all of it kept in %s"
                 : "openrac-xbox: the single save game could not be split (%d moved, %d already there; %s): it stays as it was",
              m.moved, m.stayed, kept);
    line[sizeof line - 1] = 0;
    say(line);
    return ok;
}

/* The game's own folder, whole: the game takes it for no save at all when a file is missing or its size is
 * wrong, and refuses to load, though the saves are here (copied to another console, say, or T: emptied).
 * With no saves and no folder it is left to the game, which asks and makes it. What the icon's files
 * hold matters only to the PlayStation 2's browser. */
static void keep_folder_whole(int saves) {
    static const struct {
        const char *name;
        DWORD size;
    } files[] = {{"icon.sys", 964}, {"static.ico", 33112}, {"BESCES-50916RATCHET", 15360},
                 {"save0.bin", SAVE_BYTES}, {"save1.bin", SAVE_BYTES}, {"save2.bin", SAVE_BYTES},
                 {"save3.bin", SAVE_BYTES}, {"save4.bin", SAVE_BYTES}};
    static const char folder[] = GAME_FOLDER "\\BESCES-50916RATCHET";
    uint8_t *bytes = NULL;
    int i, made = 0;
    if (!is_folder(folder)) {
        if (!saves)
            return;
        CreateDirectoryA(folder, NULL);
    }
    for (i = 0; i < (int)(sizeof files / sizeof *files); ++i) {
        char path[80];
        DWORD size;
        _snprintf(path, sizeof path, "%s\\%s", folder, files[i].name);
        if (file_size(path, &size) && size == files[i].size)
            continue;
        if (!bytes && (bytes = (uint8_t *)malloc(SAVE_BYTES)) == NULL)
            return;
        if (files[i].size == SAVE_BYTES)
            make_empty(bytes);
        else
            memset(bytes, 0, files[i].size);
        made += place_file(path, bytes, files[i].size);
    }
    free(bytes);
    if (made) {
        char line[96];
        _snprintf(line, sizeof line, "openrac-xbox: %d files of the game's save folder made again", made);
        say(line);
    }
}

/* ---- For the card library ---- */

int openrac_xbox_cards_dir(char *out, unsigned size) {
    char path[MAX_PATH], line[200];
    int i, n = 0;
    for (i = 0; i < SLOTS; ++i)
        tidy_slot(i);
    g_separate = take_old_card();
    if (g_separate) {
        CreateDirectoryA(GAME_FOLDER, NULL);
        strncpy(out, GAME_FOLDER, size);
        out[size - 1] = 0;
        for (i = 0; i < SLOTS; ++i)
            n += g_slots[i].dir[0] != 0;
        keep_folder_whole(n);
        _snprintf(line, sizeof line, "openrac-xbox: %d saves in U:, each a save game of its own%s", n,
                  openrac_xbox_save_images[0] ? "" : " (no pictures of their own)");
        say(line);
        g_logging = 1;
        return 1;
    }
    g_logging = 1;
    /* As before, then: the whole folder as one save game. */
    if (XCreateSaveGame("U:\\", L"Memory Card", OPEN_ALWAYS, 0, path, sizeof path) != ERROR_SUCCESS || strlen(path) + 1 > size) {
        strncpy(out, GAME_FOLDER, size);
        out[size - 1] = 0;
        return 0;
    }
    strncpy(out, path, size);
    out[size - 1] = 0;
    return 1;
}

int openrac_xbox_saves_apart(void) {
    int i;
    for (i = 0; i < g_early_count; ++i)
        openrac_xbox_log_info(g_early[i]);
    g_early_count = 0;
    return g_separate;
}

const char *openrac_xbox_save_path(int slot) {
    if (!g_separate || slot < 0 || slot >= SLOTS || !g_slots[slot].dir[0] || g_slots[slot].emptied)
        return NULL;
    return g_slots[slot].file;
}

int openrac_xbox_save_room(void) {
    ULARGE_INTEGER avail, total, unused;
    if (!GetDiskFreeSpaceExA("U:\\", &avail, &total, &unused))
        return 1;
    /* The save, its picture and its name, and the folder itself: 16 KB clusters each. */
    return avail.QuadPart >= SAVE_BYTES + 8 * 16384;
}

void openrac_xbox_save_emptied(int slot) {
    if (slot >= 0 && slot < SLOTS)
        g_slots[slot].emptied = 1;
}

void openrac_xbox_sfx_mark(void); /* xbox_audio.h */

int openrac_xbox_save_put(int slot, const void *bytes, unsigned size) {
    char line[120];
    LARGE_INTEGER a, b, freq;
    int ok;
    if (slot < 0 || slot >= SLOTS || !real_save((const uint8_t *)bytes, size))
        return 0;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&a);
    ok = put_save(slot, bytes, size);
    QueryPerformanceCounter(&b);
    if (ok)
        g_slots[slot].emptied = 0;
    _snprintf(line, sizeof line, "save %d %s in %.1f ms", slot + 1, ok ? "written" : "could not be written",
              (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)freq.QuadPart);
    say(line);
    openrac_xbox_sfx_mark();
    return ok;
}

/* The port's own options (xbox_settings.h), each in a file of one line. */
static const struct {
    const char *file, *key;
} g_settings[] = {
    {"T:\\display.ini", "widescreen="},
    {"T:\\sound.ini", "surround="},
    {"T:\\controls.ini", "vibration="},
};

int openrac_xbox_setting_load(openrac_xbox_setting which) {
    const size_t key = strlen(g_settings[which].key);
    char text[32], value;
    DWORD n = 0;
    HANDLE f = CreateFileA(g_settings[which].file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return -1;
    if (!ReadFile(f, text, sizeof text - 1, &n, NULL))
        n = 0;
    CloseHandle(f);
    text[n] = 0;
    if (strncmp(text, g_settings[which].key, key) != 0)
        return -1;
    value = text[key];
    return value == '0' || value == '1' ? value - '0' : -1;
}

void openrac_xbox_setting_keep(openrac_xbox_setting which, int on) {
    char text[32];
    DWORD n = 0;
    HANDLE f = CreateFileA(g_settings[which].file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    int kept = 0;
    _snprintf(text, sizeof text, "%s%d\r\n", g_settings[which].key, on != 0);
    if (f != INVALID_HANDLE_VALUE) {
        kept = WriteFile(f, text, (DWORD)strlen(text), &n, NULL) && n == strlen(text);
        CloseHandle(f);
    }
    text[strlen(text) - 2] = 0;
    say(text);
    if (!kept)
        say("options: the choice could not be kept");
}

int openrac_xbox_wide_load(void) { return openrac_xbox_setting_load(OPENRAC_XBOX_WIDESCREEN); }
void openrac_xbox_wide_keep(int on) { openrac_xbox_setting_keep(OPENRAC_XBOX_WIDESCREEN, on); }
