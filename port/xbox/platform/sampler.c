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
/* The ring: about 16 s of samples (a millisecond apart), for the profile file; the log's line
 * counts the latest second of them. */
#define SAMPLES 16384
#define RECENT 1024

volatile DWORD openrac_xbox_hook_thread;
volatile DWORD openrac_xbox_hook_original;
volatile DWORD openrac_xbox_hook_next;
volatile DWORD openrac_xbox_hook_samples[SAMPLES];
/* The same for the render thread (openrac_xbox_sampler_watch_render): its own ring. */
volatile DWORD openrac_xbox_hook_thread2;
volatile DWORD openrac_xbox_hook_next2;
volatile DWORD openrac_xbox_hook_samples2[SAMPLES];

/* Who called: where the kernel has been entered from, or the copying and comparing (fastmem.c), is more than
 * that they run. For a sample in either, the first address of this program's code on the thread's stack goes
 * down in place of its own, with a bit to say so: profile_report.py tells them apart. */
#define CALLED_KERNEL 0x40000000u
#define CALLED_MEMORY 0x20000000u
static DWORD g_code_low, g_code_high;
extern char openrac_xbox_at_memcpy[] __asm__("_memcpy"), openrac_xbox_at_memset[] __asm__("_memset"),
    openrac_xbox_at_memcmp[] __asm__("_memcmp");
/* memcpy, memmove and memset lie one after another; memcmp somewhere else. */
static __inline int in_memory(DWORD at) {
    return (at >= (DWORD)openrac_xbox_at_memcpy && at < (DWORD)openrac_xbox_at_memset + 0x80u)
           || (at >= (DWORD)openrac_xbox_at_memcmp && at < (DWORD)openrac_xbox_at_memcmp + 0xC0u);
}

DWORD __cdecl openrac_xbox_sample_of(const DWORD *frame) { /* eip, cs, eflags, then the stack as it was */
    const DWORD eip = frame[0];
    const int kernel = eip >= 0x80000000u, memory = in_memory(eip);
    int i;
    if (!kernel && !memory)
        return eip;
    for (i = 3; i < (memory ? 12 : 90); ++i) {
        const DWORD v = frame[i];
        if (((DWORD)&frame[i] & 0xFFFu) == 0 && i > 3) /* never into the next page: it may not be there */
            break;
        /* (After a call: E8 and its distance, or FF and up to six bytes of where. What lies between the
         * sections is data, and its addresses are on the stack too.) */
        if (v >= g_code_low && v < g_code_high && !in_memory(v)
            && MmIsAddressValid((void *)(v - 6)) && MmIsAddressValid((void *)(v - 1))
            && (((const unsigned char *)v)[-5] == 0xE8 || ((const unsigned char *)v)[-6] == 0xFF
                || ((const unsigned char *)v)[-2] == 0xFF || ((const unsigned char *)v)[-3] == 0xFF))
            return v | (kernel ? CALLED_KERNEL : CALLED_MEMORY);
    }
    return eip;
}

void openrac_xbox_clock_hook(void);
__asm__(
    ".text\n"
    ".globl _openrac_xbox_clock_hook\n"
    "_openrac_xbox_clock_hook:\n"
    "    pushl %eax\n"
    "    pushl %ecx\n"
    "    movl %fs:0x28, %eax\n"
    "    cmpl _openrac_xbox_hook_thread, %eax\n"
    "    jne 2f\n"
    "    pushl %edx\n"
    "    leal 12(%esp), %eax\n"
    "    cld\n"
    "    pushl %eax\n"
    "    call _openrac_xbox_sample_of\n"
    "    addl $4, %esp\n"
    "    popl %edx\n"
    "    movl _openrac_xbox_hook_next, %ecx\n"
    "    andl $16383, %ecx\n"
    "    movl %eax, _openrac_xbox_hook_samples(,%ecx,4)\n"
    "    incl _openrac_xbox_hook_next\n"
    "    jmp 1f\n"
    "2:\n"
    "    cmpl _openrac_xbox_hook_thread2, %eax\n"
    "    jne 1f\n"
    "    pushl %edx\n"
    "    leal 12(%esp), %eax\n"
    "    cld\n"
    "    pushl %eax\n"
    "    call _openrac_xbox_sample_of\n"
    "    addl $4, %esp\n"
    "    popl %edx\n"
    "    movl _openrac_xbox_hook_next2, %ecx\n"
    "    andl $16383, %ecx\n"
    "    movl %eax, _openrac_xbox_hook_samples2(,%ecx,4)\n"
    "    incl _openrac_xbox_hook_next2\n"
    "1:\n"
    "    popl %ecx\n"
    "    popl %eax\n"
    "    jmp *_openrac_xbox_hook_original\n");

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

/* The most frequent addresses in the latest samples, most frequent first, as text. */
int openrac_xbox_sampler_report(char *out, size_t size) {
    static DWORD copy[RECENT];
    DWORD top_addr[12] = {0};
    unsigned top_count[12] = {0};
    DWORD taken = openrac_xbox_hook_next;
    int n = taken < RECENT ? (int)taken : RECENT, i, j, k;
    size_t at = 0;

    for (i = 0; i < n; ++i)
        copy[i] = openrac_xbox_hook_samples[(taken - (DWORD)n + (DWORD)i) & (SAMPLES - 1)];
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
    at += _snprintf(out + at, size - at, "samples %lu:", (unsigned long)taken);
    for (k = 0; k < 12 && top_count[k] && at < size; ++k)
        at += _snprintf(out + at, size - at, " %08lx x%u", (unsigned long)top_addr[k], top_count[k]);
    if (at >= size)
        at = size - 1;
    out[at] = 0;
    return (int)at;
}

/* The render thread is sampled too, from the call on: it has its own file. */
void openrac_xbox_sampler_watch_render(void) {
    DWORD thread;
    __asm__ __volatile__("movl %%fs:0x28, %0" : "=r"(thread));
    openrac_xbox_hook_thread2 = thread;
}

typedef struct {
    DWORD dumped, written;
    int started;
} DumpState;

/* Appends the ring's samples taken since the last call to `path` (a new file at the session's
 * first call), as a chunk: "PRF1", the frame, the count, then the addresses (little-endian words).
 * The file stops growing at 8 MB. Symbolised on the PC against the build's symbols. */
static void dump_ring(const char *path, unsigned long frame, volatile DWORD *samples, DWORD now, DumpState *st) {
    static DWORD chunk[SAMPLES];
    DWORD count = now - st->dumped, i, put = 0;
    DWORD head[3];
    HANDLE f;

    if (count > SAMPLES)
        count = SAMPLES;
    st->dumped = now;
    if (count == 0 || st->written > (8u << 20))
        return;
    for (i = 0; i < count; ++i)
        chunk[i] = samples[(now - count + i) & (SAMPLES - 1)];
    f = CreateFileA(path, GENERIC_WRITE, 0, NULL, st->started ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return;
    st->started = 1;
    SetFilePointer(f, 0, NULL, FILE_END);
    memcpy(&head[0], "PRF1", 4);
    head[1] = (DWORD)frame;
    head[2] = count;
    WriteFile(f, head, sizeof head, &put, NULL);
    WriteFile(f, chunk, count * 4, &put, NULL);
    st->written += sizeof head + count * 4;
    CloseHandle(f);
}

void openrac_xbox_sampler_dump(const char *path, unsigned long frame) {
    static DumpState st;
    dump_ring(path, frame, openrac_xbox_hook_samples, openrac_xbox_hook_next, &st);
}

void openrac_xbox_sampler_dump_render(const char *path, unsigned long frame) {
    static DumpState st;
    dump_ring(path, frame, openrac_xbox_hook_samples2, openrac_xbox_hook_next2, &st);
}

#ifdef OPENRAC_COUNT_BLOCKS
/* What the compiler's block counts ask their library for; a debugger reads them (tools/block_counts.py). */
int __llvm_profile_runtime;
#endif
