/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Where the game's thread is: a sampling profiler for a console with no debugger. A kernel timer
 * runs a DPC every 10 ms; a DPC runs right after the clock interrupt, so the interrupted
 * instruction's address is in the interrupt's frame (EIP, CS 0x08, EFLAGS with IF) on the stack:
 * the interrupted thread's own, or, when the kernel moved to a stack of its own for DPCs, the one
 * the saved stack pointer leads back to. Only samples of the game's thread are kept.
 *
 * The console (console.c) reads the samples when the game's frames stop: the addresses most often
 * seen are where it is stuck. They are this XBE's addresses; build/xbox/sent/<build>.syms names
 * them. Nothing here stops or changes the game: a sample that cannot be read is dropped.
 */
#include <xtl.h>
#include <stdio.h>
#include <string.h>

#include "openrac/xbox_console.h"

/* The kernel timer and DPC calls (KeInitializeDpc, KeInitializeTimerEx, KeSetTimerEx,
 * KeGetCurrentThread) are declared by the SDK's xboxkrnl headers, through <xtl.h>. */

#define SAMPLES 1024

static KDPC g_dpc;
static KTIMER g_timer;
static PKTHREAD g_game_thread;
static DWORD g_stack_low, g_stack_high;
static DWORD g_code_low, g_code_high;
static volatile DWORD g_samples[SAMPLES];
static volatile LONG g_next;
static volatile LONG g_taken, g_missed;

static int in_code(DWORD v) {
    return v >= g_code_low && v < g_code_high;
}

/* Finds an interrupt frame (EIP in the code, CS 0x08, EFLAGS with IF) in `count` words from `at`. */
static DWORD find_frame(const DWORD *at, int count) {
    int i;
    for (i = 0; i + 2 < count; ++i)
        if (in_code(at[i]) && at[i + 1] == 0x08u && (at[i + 2] & 0x200u) && at[i + 2] < 0x400000u)
            return at[i];
    return 0;
}

static VOID __attribute__((stdcall)) on_tick(PKDPC dpc, PVOID context, PVOID arg1, PVOID arg2) {
    DWORD esp, eip = 0;
    const DWORD *stack;
    int i;
    (void)dpc;
    (void)context;
    (void)arg1;
    (void)arg2;

    if (KeGetCurrentThread() != g_game_thread)
        return;
    __asm__ __volatile__("movl %%esp, %0" : "=r"(esp));
    stack = (const DWORD *)esp;

    /* On the game thread's own stack: the frame is a little above this DPC's. */
    if (esp >= g_stack_low && esp < g_stack_high) {
        int words = (int)((g_stack_high - esp) / 4);
        eip = find_frame(stack, words < 512 ? words : 512);
    } else {
        /* On a DPC stack: a saved stack pointer leads back to the game thread's. */
        for (i = 0; i < 256 && !eip; ++i) {
            DWORD v = stack[i];
            if (v >= g_stack_low && v < g_stack_high && (v & 3) == 0) {
                int words = (int)((g_stack_high - v) / 4);
                eip = find_frame((const DWORD *)v, words < 256 ? words : 256);
            }
        }
    }

    if (eip) {
        g_samples[(DWORD)InterlockedIncrement(&g_next) % SAMPLES] = eip;
        InterlockedIncrement(&g_taken);
    } else {
        InterlockedIncrement(&g_missed);
    }
}

/* The XBE's executable sections, from its header in memory (the image starts at 0x10000). */
static void find_code(void) {
    const unsigned char *xbe = (const unsigned char *)0x10000;
    DWORD count = *(const DWORD *)(xbe + 0x11C);
    const unsigned char *section = (const unsigned char *)*(const DWORD *)(xbe + 0x120);
    DWORD i;

    g_code_low = 0xFFFFFFFFu;
    g_code_high = 0;
    for (i = 0; i < count && i < 64; ++i, section += 0x38) {
        DWORD flags = *(const DWORD *)(section + 0x0);
        DWORD start = *(const DWORD *)(section + 0x4);
        DWORD size = *(const DWORD *)(section + 0x8);
        if (flags & 0x4) { /* executable */
            if (start < g_code_low)
                g_code_low = start;
            if (start + size > g_code_high)
                g_code_high = start + size;
        }
    }
    if (g_code_high == 0) {
        g_code_low = 0x11000u;
        g_code_high = 0x02000000u;
    }
}

void openrac_xbox_sampler_start(void) {
    LARGE_INTEGER due;
    DWORD esp;

    find_code();
    g_game_thread = KeGetCurrentThread();
    __asm__ __volatile__("movl %%esp, %0" : "=r"(esp));
    /* The game thread's stack: the stack set in the XBE (1 MB) lies below this point. */
    g_stack_low = esp - 0x110000u;
    g_stack_high = esp + 0x4000u;

    KeInitializeDpc(&g_dpc, on_tick, NULL);
    KeInitializeTimerEx(&g_timer, SynchronizationTimer);
    due.QuadPart = -100000; /* 10 ms from now */
    KeSetTimerEx(&g_timer, due, 10, &g_dpc);
}

/* The most frequent addresses in the latest samples, most frequent first, as text. */
int openrac_xbox_sampler_report(char *out, size_t size) {
    DWORD copy[SAMPLES];
    DWORD top_addr[6] = {0};
    unsigned top_count[6] = {0};
    LONG taken = g_taken, missed = g_missed;
    int n = taken < SAMPLES ? (int)taken : SAMPLES, i, j, k;
    size_t at = 0;

    for (i = 0; i < n; ++i)
        copy[i] = g_samples[i];
    /* Count each distinct address (n is small: a plain count is enough). */
    for (i = 0; i < n; ++i) {
        unsigned c = 0;
        if (copy[i] == 0)
            continue;
        for (j = i; j < n; ++j)
            if (copy[j] == copy[i]) {
                if (j != i)
                    copy[j] = 0;
                ++c;
            }
        for (k = 0; k < 6; ++k)
            if (c > top_count[k]) {
                memmove(&top_count[k + 1], &top_count[k], (5 - k) * sizeof(top_count[0]));
                memmove(&top_addr[k + 1], &top_addr[k], (5 - k) * sizeof(top_addr[0]));
                top_count[k] = c;
                top_addr[k] = copy[i];
                break;
            }
    }
    at += _snprintf(out + at, size - at, "samples %ld (missed %ld):", (long)taken, (long)missed);
    for (k = 0; k < 6 && top_count[k] && at < size; ++k)
        at += _snprintf(out + at, size - at, " %08lx x%u", (unsigned long)top_addr[k], top_count[k]);
    if (at >= size)
        at = size - 1;
    out[at] = 0;
    return (int)at;
}
