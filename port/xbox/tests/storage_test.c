/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox's saves (xbox/platform/storage.c) on a PC, with the power cut at every change to the disk
 * in turn: no save may ever be lost. Run by itself:
 *
 *   clang -fshort-wchar -Iport/xbox/tests/fake -Iport/xbox/include -Isdk/include -g \
 *       port/xbox/tests/storage_test.c -o /tmp/storage_test && /tmp/storage_test
 */
#include <dirent.h>
#include <errno.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../platform/storage.c"

/* ---- The disk: T: and U: folders of a scratch one ---- */

static char g_root[64];
static jmp_buf g_power;
static int g_left; /* The changes until the power goes; -1: never. */
static int g_full; /* The disk takes no more bytes. */
static DWORD g_error;

static const char *real_path(const char *p) {
    static char out[4][512];
    static int n;
    char *o = out[n = (n + 1) & 3];
    snprintf(o, 512, "%s/%c%s", g_root, p[0], p + 2);
    for (char *c = o; *c; ++c)
        if (*c == '\\')
            *c = '/';
    for (size_t k = strlen(o); k && o[k - 1] == '/';)
        o[--k] = 0;
    return o;
}

/* One change to the disk is about to be made: the power may go instead. */
static void change(void) {
    if (g_left >= 0 && g_left-- == 0)
        longjmp(g_power, 1);
}

BOOL GetFileAttributesExA(const char *p, int k, void *d) {
    struct stat s;
    WIN32_FILE_ATTRIBUTE_DATA *a = d;
    if (stat(real_path(p), &s))
        return 0;
    a->dwFileAttributes = S_ISDIR(s.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    a->nFileSizeLow = (DWORD)s.st_size;
    return 1;
}
DWORD GetFileAttributesA(const char *p) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    return GetFileAttributesExA(p, 0, &a) ? a.dwFileAttributes : INVALID_FILE_ATTRIBUTES;
}
HANDLE CreateFileA(const char *p, DWORD access, DWORD s, void *x, DWORD how, DWORD f, HANDLE t) {
    if (access == GENERIC_WRITE)
        change();
    FILE *h = fopen(real_path(p), access == GENERIC_WRITE ? "wb" : "rb");
    return h ? (HANDLE)h : INVALID_HANDLE_VALUE;
}
DWORD GetFileSize(HANDLE h, DWORD *x) {
    struct stat s;
    fstat(fileno(h), &s);
    return (DWORD)s.st_size;
}
BOOL ReadFile(HANDLE h, void *b, DWORD n, DWORD *got, void *x) {
    *got = (DWORD)fread(b, 1, n, h);
    return 1;
}
BOOL WriteFile(HANDLE h, const void *b, DWORD n, DWORD *put, void *x) {
    if (g_left == 0) {
        fwrite(b, 1, n / 2, h); /* half of it reached the disk */
        fclose(h);
    }
    change();
    *put = (DWORD)fwrite(b, 1, g_full ? n / 2 : n, h);
    return !g_full;
}
BOOL FlushFileBuffers(HANDLE h) { return fflush(h) == 0; }
BOOL CloseHandle(HANDLE h) { return fclose(h) == 0; }
BOOL DeleteFileA(const char *p) {
    if (access(real_path(p), F_OK))
        return 0;
    change();
    return unlink(real_path(p)) == 0;
}
BOOL MoveFileA(const char *a, const char *b) {
    if (access(real_path(b), F_OK) == 0)
        return 0; /* the Xbox's takes no file's place */
    change();
    return rename(real_path(a), real_path(b)) == 0;
}
BOOL CreateDirectoryA(const char *p, void *x) {
    if (access(real_path(p), F_OK) == 0)
        return 0;
    change();
    return mkdir(real_path(p), 0755) == 0;
}
BOOL RemoveDirectoryA(const char *p) {
    if (access(real_path(p), F_OK))
        return 0;
    change();
    return rmdir(real_path(p)) == 0;
}
HANDLE FindFirstFileA(const char *q, WIN32_FIND_DATAA *d) {
    char folder[300];
    snprintf(folder, sizeof folder, "%s", q);
    *strrchr(folder, '\\') = 0;
    DIR *h = opendir(real_path(folder));
    g_error = h ? ERROR_NO_MORE_FILES : 3;
    if (!h)
        return INVALID_HANDLE_VALUE;
    struct { DIR *d; char f[300]; } *s = malloc(sizeof *s);
    s->d = h;
    strcpy(s->f, folder);
    if (FindNextFileA(s, d))
        return s;
    FindClose(s);
    return INVALID_HANDLE_VALUE;
}
BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA *d) {
    struct { DIR *d; char f[300]; } *s = h;
    struct dirent *e;
    char p[600];
    do
        e = readdir(s->d);
    while (e && e->d_name[0] == '.' && (!e->d_name[1] || e->d_name[1] == '.'));
    if (!e)
        return 0;
    snprintf(d->cFileName, sizeof d->cFileName, "%s", e->d_name);
    snprintf(p, sizeof p, "%s\\%s", s->f, e->d_name);
    d->dwFileAttributes = GetFileAttributesA(p);
    return 1;
}
BOOL FindClose(HANDLE h) {
    closedir(*(DIR **)h);
    free(h);
    return 1;
}
DWORD GetLastError(void) { return g_error; }
BOOL GetDiskFreeSpaceExA(const char *p, ULARGE_INTEGER *a, ULARGE_INTEGER *b, ULARGE_INTEGER *c) {
    a->QuadPart = b->QuadPart = c->QuadPart = 1u << 30;
    return 1;
}
BOOL QueryPerformanceCounter(LARGE_INTEGER *a) { a->QuadPart = 0; return 1; }
BOOL QueryPerformanceFrequency(LARGE_INTEGER *a) { a->QuadPart = 1000; return 1; }

/* As the library's (xsaveapi.c): a folder named by the name's hash, a file in it holding the name. */
static void names(const WCHAR *name, char *dir, char *meta) {
    folder_of_name(name, dir);
    sprintf(meta, "%s\\SaveMeta.xbx", dir);
}
static int named(const char *meta, const WCHAR *name) {
    DWORD n;
    uint8_t *b = read_file(meta, &n);
    size_t k = 0;
    while (name[k])
        ++k;
    int ok = b && n == 2 * k && !memcmp(b, name, n);
    free(b);
    return ok;
}
DWORD XCreateSaveGame(const char *root, const WCHAR *name, DWORD how, DWORD f, char *out, unsigned size) {
    char dir[32], meta[64];
    DWORD put;
    size_t k = 0;
    names(name, dir, meta);
    if (how == OPEN_EXISTING || GetFileAttributesA(dir) != INVALID_FILE_ATTRIBUTES) {
        if (!named(meta, name))
            return 82;
    } else {
        while (name[k])
            ++k;
        CreateDirectoryA(dir, 0);
        HANDLE h = CreateFileA(meta, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
        WriteFile(h, name, 2 * k, &put, 0);
        CloseHandle(h);
    }
    snprintf(out, size, "%s\\", dir);
    return 0;
}
static int wipe(const char *folder, const char *name, int is_dir, void *data) {
    char p[300];
    snprintf(p, sizeof p, "%s\\%s", folder, name);
    return is_dir ? for_each(p, wipe, 0) && RemoveDirectoryA(p) : DeleteFileA(p);
}
DWORD XDeleteSaveGame(const char *root, const WCHAR *name) {
    char dir[32], meta[64];
    names(name, dir, meta);
    if (!named(meta, name))
        return 82;
    return for_each(dir, wipe, 0) && RemoveDirectoryA(dir) ? 0 : 5;
}

void openrac_xbox_console_line(const char *t, size_t n) { (void)t; }
void openrac_xbox_log_info(const char *t) { (void)t; }
void openrac_xbox_sfx_mark(void) {}
const unsigned openrac_xbox_save_image_bytes = 4096;
static const unsigned char image[4096] = {1, 2, 3};
const unsigned char *const openrac_xbox_save_images[5] = {image, image, image, image, image};

/* ---- The test ---- */

static int g_failed;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("%s:%d: %s\n", __FILE__, __LINE__, #c);                                                             \
            ++g_failed;                                                                                                \
        }                                                                                                              \
    } while (0)

#define CARD "U:\\E7603C92A38D"
#define FOLDER "BESCES-50916RATCHET"

/* A save the storage knows for one: the level (-1 for an empty slot) and a mark to tell it by. */
static void make_save(uint8_t *s, int level, uint8_t mark) {
    uint32_t at = 8, n = OPENRAC_RAC1_SAVE_GAME_BYTES;
    int part;
    memset(s, 0, SAVE_BYTES);
    ((uint32_t *)s)[0] = OPENRAC_RAC1_SAVE_GAME_BYTES;
    ((uint32_t *)s)[1] = OPENRAC_RAC1_SAVE_LEVEL_BYTES;
    for (part = 0; part < 21; ++part, at += n, n = OPENRAC_RAC1_SAVE_LEVEL_BYTES) {
        uint32_t k, q = at + 8;
        const openrac_rac1_save_block *b = part ? openrac_rac1_save_level_blocks : openrac_rac1_save_game_blocks;
        const uint32_t count = part ? OPENRAC_RAC1_SAVE_LEVEL_BLOCKS : OPENRAC_RAC1_SAVE_GAME_BLOCKS;
        for (k = 0; k < count; ++k) {
            memcpy(s + q, &b[k], 8);
            if (!part && b[k].id == 0)
                memcpy(s + q + 8, &level, 4);
            if (!part && b[k].id == 1)
                s[q + 8] = mark;
            q += 8 + ((b[k].size + 3) & ~3);
        }
        memset(s + q, 0xFF, 4);
        ((uint32_t *)(s + at))[0] = n - 8;
        ((uint32_t *)(s + at))[1] = openrac_rac1_save_checksum(s + at + 8, n - 8);
    }
}

static void fresh_disk(void) {
    char cmd[200];
    snprintf(cmd, sizeof cmd, "rm -rf %s && mkdir -p %s/T %s/U", g_root, g_root, g_root);
    CHECK(system(cmd) == 0);
}

/* A start of the console: nothing in memory from the run before. */
static void start(void) {
    char dir[260];
    memset(g_slots, 0, sizeof g_slots);
    g_separate = g_logging = 0;
    openrac_xbox_cards_dir(dir, sizeof dir);
    if (g_left < 0 && !g_full)
        CHECK(g_separate && !strcmp(dir, GAME_FOLDER));
}

static uint8_t g_saves[5][SAVE_BYTES], g_empty[SAVE_BYTES], g_next[SAVE_BYTES];

/* The card of the builds before, `used` slots (a bit each) with a game in them. */
static void old_card(int used) {
    static const WCHAR name[] = L"Memory Card";
    char p[200];
    int i;
    CHECK(XCreateSaveGame("U:\\", name, OPEN_ALWAYS, 0, p, sizeof p) == 0 && !strcmp(p, CARD "\\"));
    CreateDirectoryA(CARD "\\" FOLDER, 0);
    write_file(CARD "\\" FOLDER "\\icon.sys", g_empty, 964);
    write_file(CARD "\\" FOLDER "\\static.ico", g_empty, 33112);
    write_file(CARD "\\" FOLDER "\\" FOLDER, g_empty, 15360);
    for (i = 0; i < 5; ++i) {
        sprintf(p, CARD "\\" FOLDER "\\save%d.bin", i);
        write_file(p, used >> i & 1 ? g_saves[i] : g_empty, SAVE_BYTES);
    }
}

/* After a start: every game of the old card in its own save game, the game's folder whole and empty. */
static void check_moved(int used) {
    char p[200];
    int i;
    DWORD n;
    CHECK(!is_folder(CARD));
    CHECK(same_file(GAME_FOLDER "\\" FOLDER "\\" FOLDER, g_empty, 15360));
    CHECK(same_file(GAME_FOLDER "\\" FOLDER "\\icon.sys", g_empty, 964));
    for (i = 0; i < 5; ++i) {
        const char *s = openrac_xbox_save_path(i);
        CHECK((s != NULL) == (used >> i & 1));
        if (s)
            CHECK(same_file(s, g_saves[i], SAVE_BYTES));
        sprintf(p, GAME_FOLDER "\\" FOLDER "\\save%d.bin", i);
        uint8_t *b = read_file(p, &n);
        CHECK(b && empty_slot(b, n));
        if (b && used != 31)
            CHECK(!memcmp(b, g_empty, SAVE_BYTES));
        free(b);
        sprintf(p, "T:\\memcard_before\\" FOLDER "\\save%d.bin", i);
        CHECK(same_file(p, used >> i & 1 ? g_saves[i] : g_empty, SAVE_BYTES));
    }
}

/* Runs `act` with the power cut before the nth change, for every n it makes; `after` checks the start after. */
static int cut(void (*set)(int), void (*act)(int), void (*after)(int), int arg) {
    int n;
    for (n = 0;; ++n) {
        volatile int whole = 0;
        g_left = -1;
        set(arg);
        g_left = n;
        if (setjmp(g_power) == 0) {
            act(arg);
            whole = 1;
        }
        g_left = -1;
        start();
        after(arg);
        if (whole)
            return n;
    }
}

static void set_card(int used) { fresh_disk(); old_card(used); }
static void act_start(int x) { start(); }
static void set_saved(int slot) {
    fresh_disk();
    start();
    if (slot >= 10)
        CHECK(openrac_xbox_save_put(slot - 10, g_saves[slot - 10], SAVE_BYTES));
}
static void act_put(int slot) { openrac_xbox_save_put(slot % 10, g_next, SAVE_BYTES); }
static void after_put(int slot) {
    const char *s = openrac_xbox_save_path(slot % 10);
    if (slot >= 10)
        CHECK(s && (same_file(s, g_saves[slot - 10], SAVE_BYTES) || same_file(s, g_next, SAVE_BYTES)));
    else
        CHECK(!s || same_file(s, g_next, SAVE_BYTES));
    /* And the slot can be saved in again. */
    CHECK(openrac_xbox_save_put(slot % 10, g_next, SAVE_BYTES));
    CHECK(same_file(openrac_xbox_save_path(slot % 10), g_next, SAVE_BYTES));
}

int main(void) {
    int i, used;
    snprintf(g_root, sizeof g_root, "/tmp/storage_test_%d", (int)getpid());
    g_left = -1;
    make_save(g_empty, -1, 0);
    make_save(g_next, 3, 99);
    for (i = 0; i < 5; ++i)
        make_save(g_saves[i], i * 4, (uint8_t)(i + 1));
    CHECK(real_save(g_next, SAVE_BYTES) && !real_save(g_empty, SAVE_BYTES) && empty_slot(g_empty, SAVE_BYTES));
    CHECK(openrac_rac1_save_check(g_next, SAVE_BYTES) == OPENRAC_RAC1_SAVE_OK);

    /* The old card, with every set of used slots; then with the power cut at every change. */
    for (used = 0; used < 32; ++used) {
        set_card(used);
        start();
        check_moved(used);
        start();
        check_moved(used);
    }
    printf("the old card split: %d places to cut the power\n", cut(set_card, act_start, check_moved, 1));
    printf("  every slot used: %d\n", cut(set_card, act_start, check_moved, 31));
    printf("a first save in a slot: %d\n", cut(set_saved, act_put, after_put, 2));
    printf("a save over a save: %d\n", cut(set_saved, act_put, after_put, 12));

    /* A full disk: the old card stays, then the save before stays. */
    set_card(5);
    g_full = 1;
    start();
    CHECK(!g_separate && same_file(CARD "\\" FOLDER "\\save0.bin", g_saves[0], SAVE_BYTES)
          && same_file(CARD "\\" FOLDER "\\save2.bin", g_saves[2], SAVE_BYTES));
    g_full = 0;
    start();
    check_moved(5);
    g_full = 1;
    CHECK(!openrac_xbox_save_put(0, g_next, SAVE_BYTES) && !openrac_xbox_save_put(1, g_next, SAVE_BYTES));
    g_full = 0;
    CHECK(same_file(openrac_xbox_save_path(0), g_saves[0], SAVE_BYTES) && !openrac_xbox_save_path(1));
    start();
    check_moved(5);

    /* The game empties a slot: its save waits, unseen, for the next one or the next start. */
    openrac_xbox_save_emptied(0);
    CHECK(!openrac_xbox_save_path(0));
    start();
    CHECK(same_file(openrac_xbox_save_path(0), g_saves[0], SAVE_BYTES));
    openrac_xbox_save_emptied(0);
    CHECK(openrac_xbox_save_put(0, g_next, SAVE_BYTES) && same_file(openrac_xbox_save_path(0), g_next, SAVE_BYTES));

    /* An empty or broken file never takes a save's place. */
    CHECK(!openrac_xbox_save_put(0, g_empty, SAVE_BYTES));
    memcpy(g_next, g_saves[4], SAVE_BYTES);
    g_next[9000] ^= 1;
    CHECK(!openrac_xbox_save_put(0, g_next, SAVE_BYTES) && openrac_xbox_save_path(0));

    /* An older build's card comes back after the split: a used slot keeps its save, a free one takes the card's. */
    start();
    old_card(3);
    start();
    CHECK(!is_folder(CARD) && !same_file(openrac_xbox_save_path(0), g_saves[0], SAVE_BYTES));
    CHECK(same_file(openrac_xbox_save_path(1), g_saves[1], SAVE_BYTES));
    CHECK(same_file("T:\\memcard_before2\\" FOLDER "\\save0.bin", g_saves[0], SAVE_BYTES));

    /* The saves without the game's folder (another console): the folder whole again, the saves as they were. */
    char cmd[100];
    snprintf(cmd, sizeof cmd, "rm -rf %s/T/memcard", g_root);
    CHECK(system(cmd) == 0);
    start();
    for (i = 0; i < 5; ++i) {
        char p[100];
        DWORD n;
        sprintf(p, GAME_FOLDER "\\" FOLDER "\\save%d.bin", i);
        uint8_t *b = read_file(p, &n);
        CHECK(b && empty_slot(b, n));
        free(b);
    }
    CHECK(same_file(openrac_xbox_save_path(1), g_saves[1], SAVE_BYTES));
    /* And none made for a console with no saves: the game asks. */
    fresh_disk();
    start();
    CHECK(!is_folder(GAME_FOLDER "\\" FOLDER));

    snprintf(cmd, sizeof cmd, "rm -rf %s", g_root);
    CHECK(system(cmd) == 0);
    printf(g_failed ? "FAILED: %d\n" : "all passed\n", g_failed);
    return g_failed != 0;
}
