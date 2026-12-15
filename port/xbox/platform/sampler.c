/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Where the game's thread is: a sampling profiler for a console with no debugger. A stub in front
 * of the kernel's clock interrupt handler (every millisecond) records the interrupted address
 * whenever the game's thread was the one running. (A timer DPC cannot see it: the Xbox kernel runs
 * DPCs on a stack of their own, KPRCB.DpcStack.)
 *
 * The console (console.c) reads the samples when the game's frames stop: the addresses most often
 * seen are where it is stuck. They are this XBE's addresses; build/xbox/sent/<build>.syms names
 * them. Nothing here stops or changes the game: a sample that cannot be read is dropped.
 */
#include <xtl.h>
#include <stdio.h>
#include <string.h>

#include "openrac/xbox_console.h"

/* The clock interrupt: IRQ 0 is vector 0x30 (PRIMARY_VECTOR_BASE, nti386.h). A stub in front of
 * the kernel's handler records the interrupted address, which is at the top of the stack when an
 * interrupt enters at the kernel's own privilege, when the current thread (KPCR.PrcbData.
 * CurrentThread, fs:[0x28]) is the game's; then it goes on to the kernel's handler. */
#define CLOCK_VECTOR 0x30
#define SAMPLES 1024

volatile DWORD openrac_xbox_hook_thread;
volatile DWORD openrac_xbox_hook_original;
volatile DWORD openrac_xbox_hook_next;
volatile DWORD openrac_xbox_hook_samples[SAMPLES];
/* The return addresses of the two frames above each sample (0 when ebp is not a frame on the
 * thread's stack): who called the function it was in. */
volatile DWORD openrac_xbox_hook_caller1[SAMPLES];
volatile DWORD openrac_xbox_hook_caller2[SAMPLES];

void openrac_xbox_clock_hook(void);
__asm__(
    ".text\n"
    ".globl _openrac_xbox_clock_hook\n"
    "_openrac_xbox_clock_hook:\n"
    "    pushl %eax\n"
    "    pushl %ecx\n"
    "    pushl %edx\n"
    "    movl %fs:0x28, %edx\n"
    "    cmpl _openrac_xbox_hook_thread, %edx\n"
    "    jne 1f\n"
    "    movl 12(%esp), %eax\n"
    "    movl _openrac_xbox_hook_next, %ecx\n"
    "    andl $1023, %ecx\n"
    "    movl %eax, _openrac_xbox_hook_samples(,%ecx,4)\n"
    /* The frames above: ebp, when it lies inside the game thread's stack (its KTHREAD, still in
     * edx: StackBase at +0x1C, StackLimit at +0x20; KPCR's NtTib copy is not kept on this
     * kernel) and is word-aligned, holds the caller's ebp and, above it, the return address. */
    "    movl $0, _openrac_xbox_hook_caller1(,%ecx,4)\n"
    "    movl $0, _openrac_xbox_hook_caller2(,%ecx,4)\n"
    "    movl %ebp, %eax\n"
    "    testl $3, %eax\n"
    "    jnz 2f\n"
    "    cmpl 0x20(%edx), %eax\n"
    "    jb 2f\n"
    "    addl $8, %eax\n"
    "    cmpl 0x1C(%edx), %eax\n"
    "    ja 2f\n"
    "    movl -4(%eax), %eax\n"
    "    movl %eax, _openrac_xbox_hook_caller1(,%ecx,4)\n"
    "    movl %ebp, %eax\n"
    "    movl (%eax), %eax\n"
    "    testl $3, %eax\n"
    "    jnz 2f\n"
    "    cmpl 0x20(%edx), %eax\n"
    "    jb 2f\n"
    "    addl $8, %eax\n"
    "    cmpl 0x1C(%edx), %eax\n"
    "    ja 2f\n"
    "    movl -4(%eax), %eax\n"
    "    movl %eax, _openrac_xbox_hook_caller2(,%ecx,4)\n"
    "2:\n"
    "    incl _openrac_xbox_hook_next\n"
    "1:\n"
    "    popl %edx\n"
    "    popl %ecx\n"
    "    popl %eax\n"
    "    jmp *_openrac_xbox_hook_original\n");

static DWORD g_code_low, g_code_high;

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
    struct {
        unsigned short limit;
        unsigned long base;
    } __attribute__((packed)) idtr;
    unsigned short *gate;
    DWORD hook = (DWORD)openrac_xbox_clock_hook, cr0, thread;

    find_code();
    __asm__ __volatile__("movl %%fs:0x28, %0" : "=r"(thread));
    openrac_xbox_hook_thread = thread;

    /* The clock's gate in the interrupt table: its handler's address is in words 0 and 3. */
    __asm__ __volatile__("sidt %0" : "=m"(idtr));
    gate = (unsigned short *)(idtr.base + CLOCK_VECTOR * 8);
    openrac_xbox_hook_original = (DWORD)gate[0] | ((DWORD)gate[3] << 16);

    /* Interrupts off and the table writable (CR0.WP off) while the gate changes. */
    __asm__ __volatile__("cli\n\tmovl %%cr0, %0" : "=r"(cr0));
    __asm__ __volatile__("movl %0, %%cr0" : : "r"(cr0 & ~0x10000u));
    gate[0] = (unsigned short)(hook & 0xFFFF);
    gate[3] = (unsigned short)(hook >> 16);
    __asm__ __volatile__("movl %0, %%cr0\n\tsti" : : "r"(cr0) : "memory");
}

/* The most frequent of `n` addresses (0s skipped), most frequent first, appended as text. */
static size_t top_of(DWORD *copy, int n, int want, char *out, size_t size) {
    DWORD top_addr[12] = {0};
    unsigned top_count[12] = {0};
    int i, j, k;
    size_t at = 0;

    if (want > 12)
        want = 12;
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
        for (k = 0; k < 12; ++k)
            if (c > top_count[k]) {
                memmove(&top_count[k + 1], &top_count[k], (11 - k) * sizeof(top_count[0]));
                memmove(&top_addr[k + 1], &top_addr[k], (11 - k) * sizeof(top_addr[0]));
                top_count[k] = c;
                top_addr[k] = copy[i];
                break;
            }
    }
    for (k = 0; k < want && top_count[k] && at < size; ++k)
        at += _snprintf(out + at, size - at, " %08lx x%u", (unsigned long)top_addr[k], top_count[k]);
    if (at >= size)
        at = size - 1;
    out[at] = 0;
    return at;
}

/* The most frequent addresses in the latest samples, most frequent first, as text. */
int openrac_xbox_sampler_report(char *out, size_t size) {
    static DWORD copy[SAMPLES];
    DWORD taken = openrac_xbox_hook_next;
    int n = taken < SAMPLES ? (int)taken : SAMPLES, i;
    size_t at = 0;

    for (i = 0; i < n; ++i)
        copy[i] = openrac_xbox_hook_samples[i];
    at += _snprintf(out + at, size - at, "samples %lu:", (unsigned long)taken);
    if (at < size)
        at += top_of(copy, n, 12, out + at, size - at);
    return (int)at;
}

/* Of the samples inside the C library's copy, compare and fill functions: who called them (the
 * first frame up) and who called that (the second), most frequent first. */
int openrac_xbox_sampler_callers(char *out, size_t size) {
    static DWORD up1[SAMPLES], up2[SAMPLES];
    const DWORD fns[4] = {(DWORD)&memcpy, (DWORD)&memmove, (DWORD)&memcmp, (DWORD)&memset};
    DWORD taken = openrac_xbox_hook_next;
    int n = taken < SAMPLES ? (int)taken : SAMPLES, i, f, m = 0, in;
    size_t at = 0;

    for (i = 0; i < n; ++i) {
        DWORD a = openrac_xbox_hook_samples[i];
        in = 0;
        for (f = 0; f < 4; ++f)
            in |= a - fns[f] < 0x100;
        /* BYTECMP and the like sit just before memcpy: count them in too. */
        in |= fns[0] - a < 0x40;
        if (!in)
            continue;
        up1[m] = openrac_xbox_hook_caller1[i];
        up2[m] = openrac_xbox_hook_caller2[i];
        ++m;
    }
    at += _snprintf(out + at, size - at, "in copies %d; called from", m);
    if (at < size)
        at += top_of(up1, m, 8, out + at, size - at);
    if (at < size)
        at += _snprintf(out + at, size - at, "; and above that");
    if (at < size)
        at += top_of(up2, m, 8, out + at, size - at);
    return (int)at;
}
