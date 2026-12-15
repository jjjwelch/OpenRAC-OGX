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

void *memcpy(void *dst, const void *src, size_t n) {
    void *d = dst;
    const void *s = src;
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
    uint32_t v = (unsigned char)c;
    size_t words = n >> 2, rest = n & 3;

    v |= v << 8;
    v |= v << 16;
    __asm__ __volatile__("cld\n\t"
                         "rep stosl\n\t"
                         "movl %3, %%ecx\n\t"
                         "rep stosb"
                         : "+D"(d), "+c"(words)
                         : "a"(v), "r"(rest)
                         : "memory");
    return dst;
}

typedef uint32_t __attribute__((aligned(1), may_alias)) loose_u32;

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;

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
