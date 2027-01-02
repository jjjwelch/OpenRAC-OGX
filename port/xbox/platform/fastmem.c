/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * memcpy, memmove, memset and memcmp for the Xbox build, in place of the C library's: those move
 * and compare one byte at a time (rep movsb, rep cmpsb), and the game's own copies and fills go
 * through them (boot23's profile: a quarter of the game thread). These move four bytes at a time
 * (rep movsl / stosl, which the Pentium III runs as fast strings), with the odd bytes apart.
 *
 * Built with -fno-builtin (build_xbox.py) so the compiler does not turn their loops back into
 * calls to themselves. Defined here, the linker takes them before the library's.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Who copies how much: each call's return address and bytes, in a small table that the profile
 * line reads every 10 s (openrac_xbox_copy_report). Racy between threads; it only counts. */
#ifdef OPENRAC_COUNT_COPIES
#define COPY_SLOTS 512
#else
#define COPY_SLOTS 1
#endif
static struct {
    uintptr_t at;
    uint32_t bytes, calls;
} g_copies[COPY_SLOTS];
static uint32_t g_copy_total;

#ifdef OPENRAC_COUNT_COPIES /* 1.3% of the game thread's time */
static void count_copy(uintptr_t at, size_t n) {
    unsigned h = (unsigned)((at * 2654435761u) >> 23) & (COPY_SLOTS - 1), i;
    g_copy_total += (uint32_t)n;
    for (i = 0; i < 8; ++i) {
        unsigned j = (h + i) & (COPY_SLOTS - 1);
        if (g_copies[j].at == at || g_copies[j].at == 0) {
            g_copies[j].at = at;
            g_copies[j].bytes += (uint32_t)n;
            g_copies[j].calls++;
            return;
        }
    }
}

#else
#define count_copy(at, n) ((void)0)
#endif

/* The biggest copiers since the last report, as text; the counts start again. */
int openrac_xbox_copy_report(char *out, size_t size, unsigned frames) {
    size_t at = 0;
    int k, i;
    if (frames == 0)
        frames = 1;
    at += (size_t)snprintf(out, size, "copies %lu KB a frame:", (unsigned long)(g_copy_total / 1024 / frames));
    for (k = 0; k < 6 && at < size; ++k) {
        int best = -1;
        for (i = 0; i < COPY_SLOTS; ++i)
            if (g_copies[i].at && (best < 0 || g_copies[i].bytes > g_copies[best].bytes))
                best = i;
        if (best < 0 || g_copies[best].bytes == 0)
            break;
        at += (size_t)snprintf(out + at, size - at, " %08lx %luKB/%lu", (unsigned long)g_copies[best].at,
                               (unsigned long)(g_copies[best].bytes / 1024 / frames),
                               (unsigned long)(g_copies[best].calls / frames));
        g_copies[best].bytes = 0;
    }
    for (i = 0; i < COPY_SLOTS; ++i)
        g_copies[i].at = 0, g_copies[i].bytes = 0, g_copies[i].calls = 0;
    g_copy_total = 0;
    if (at >= size)
        at = size - 1;
    out[at] = 0;
    return (int)at;
}

typedef uint32_t __attribute__((aligned(1), may_alias)) small_u32;

void *memcpy(void *dst, const void *src, size_t n) {
    void *d = dst;
    count_copy((uintptr_t)__builtin_return_address(0), n);
    const void *s = src;
    /* Into the memory the chip reads (write-combined, from 0x80000000): the source fetched ahead
     * and whole lines streamed out. Direct3D copies every directly drawn triangle's indices into
     * its queue through here, 23% of the drawing thread with rep movsl (boot104's profile). Not
     * at interrupt level (the KPCR's Irql, fs:[0x24]), where the SSE registers are not ours. */
    if (n >= 128 && (uintptr_t)d >= 0x80000000u && (((uintptr_t)d | n) & 3) == 0) {
        unsigned char irql;
        __asm__ __volatile__("movb %%fs:0x24, %0" : "=q"(irql));
        if (irql < 2) {
            const unsigned char *f = (const unsigned char *)s;
            unsigned char *t = (unsigned char *)d;
            size_t blocks;
            while ((uintptr_t)t & 15) {
                *(uint32_t *)t = *(const uint32_t *)f;
                t += 4;
                f += 4;
                n -= 4;
            }
            blocks = n >> 5;
            n &= 31;
            __asm__ __volatile__("1:\n\t"
                                 "prefetchnta 160(%0)\n\t"
                                 "movups (%0), %%xmm0\n\t"
                                 "movups 16(%0), %%xmm1\n\t"
                                 "movntps %%xmm0, (%1)\n\t"
                                 "movntps %%xmm1, 16(%1)\n\t"
                                 "addl $32, %0\n\t"
                                 "addl $32, %1\n\t"
                                 "decl %2\n\t"
                                 "jnz 1b\n\t"
                                 "sfence"
                                 : "+r"(f), "+r"(t), "+r"(blocks)
                                 :
                                 : "xmm0", "xmm1", "memory", "cc");
            for (; n; n -= 4, t += 4, f += 4)
                *(uint32_t *)t = *(const uint32_t *)f;
            return dst;
        }
    }
    /* A few words: one by one. "rep movsl" takes some 40 cycles to begin, and most copies are these
     * (9,000 a picture in Kerwan: matrices, vectors, records). */
    if (n <= 64) {
        const unsigned char *f = (const unsigned char *)src;
        unsigned char *t = (unsigned char *)dst;
        for (; n >= 8; n -= 8, t += 8, f += 8) {
            const uint32_t a = *(const small_u32 *)f, b = *(const small_u32 *)(f + 4);
            *(small_u32 *)t = a;
            *(small_u32 *)(t + 4) = b;
        }
        if (n >= 4) {
            *(small_u32 *)t = *(const small_u32 *)f;
            n -= 4, t += 4, f += 4;
        }
        for (; n; --n)
            *t++ = *f++;
        return dst;
    }
    /* A longer one, which has most likely to come from the main memory: a kilobyte asked for at once, then
     * moved, rather than each line waited for in its turn. (No registers but the plain ones: any level.) */
    while (n >= 256) {
        const size_t piece = n < 1024 ? n & ~31u : 1024;
        const unsigned char *f = (const unsigned char *)s, *end = f + piece;
        size_t moved = piece >> 2;
        for (; f < end; f += 32)
            __asm__ __volatile__("prefetchnta (%0)" : : "r"(f));
        __asm__ __volatile__("cld\n\trep movsl" : "+D"(d), "+S"(s), "+c"(moved) : : "memory");
        n -= piece;
    }
    size_t words = n >> 2, rest = n & 3;

    __asm__ __volatile__("cld\n\t"
                         "rep movsl\n\t"
                         "movl %3, %%ecx\n\t"
                         "rep movsb"
                         : "+D"(d), "+S"(s), "+c"(words)
                         : "r"(rest)
                         : "memory");
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;

    count_copy((uintptr_t)__builtin_return_address(0), n);

    /* Forward is safe unless the destination starts inside the source. */
    if (d <= s || d >= s + n)
        return memcpy(dst, src, n);

    /* Backward: the odd bytes at the end first, then the words, from the top down. */
    {
        size_t words = n >> 2, rest = n & 3;
        unsigned char *de = (unsigned char *)dst + n - 1;
        const unsigned char *se = (const unsigned char *)src + n - 1;

        __asm__ __volatile__("std\n\t"
                             "rep movsb\n\t"
                             "subl $3, %%esi\n\t"
                             "subl $3, %%edi\n\t"
                             "movl %3, %%ecx\n\t"
                             "rep movsl\n\t"
                             "cld"
                             : "+D"(de), "+S"(se), "+c"(rest)
                             : "r"(words)
                             : "memory");
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    void *d = dst;
    count_copy((uintptr_t)__builtin_return_address(0), n);
    uint32_t v = (unsigned char)c;
    size_t words = n >> 2, rest = n & 3;

    v |= v << 8;
    v |= v << 16;
    if (n <= 64) { /* as in memcpy */
        unsigned char *t = (unsigned char *)dst;
        for (; n >= 4; n -= 4, t += 4)
            *(small_u32 *)t = v;
        for (; n; --n)
            *t++ = (unsigned char)c;
        return dst;
    }
    __asm__ __volatile__("cld\n\t"
                         "rep stosl\n\t"
                         "movl %3, %%ecx\n\t"
                         "rep stosb"
                         : "+D"(d), "+c"(words)
                         : "a"(v), "r"(rest)
                         : "memory");
    return dst;
}

typedef small_u32 loose_u32;

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;

    /* A long one a line at a time, the next ones of both asked for meanwhile: most of these are the
     * game's pictures against the copies of the last tick's, the same, and neither in the cache. */
    while (n >= 64) {
        const loose_u32 *x = (const loose_u32 *)p, *y = (const loose_u32 *)q;
        __asm__ __volatile__("prefetchnta 128(%0)\n\tprefetchnta 128(%1)" : : "r"(p), "r"(q));
        if ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3]) | (x[4] ^ y[4]) | (x[5] ^ y[5]) | (x[6] ^ y[6])
            | (x[7] ^ y[7]))
            break;
        p += 32;
        q += 32;
        n -= 32;
    }
    /* Whole words while they agree; the first difference is then found byte by byte. */
    while (n >= 4 && *(const loose_u32 *)p == *(const loose_u32 *)q) {
        p += 4;
        q += 4;
        n -= 4;
    }
    for (; n; --n, ++p, ++q)
        if (*p != *q)
            return (int)*p - (int)*q;
    return 0;
}
