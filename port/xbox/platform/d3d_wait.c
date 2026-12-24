// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The wait for the graphics chip, in place of the library's own.
//
// Direct3D's BlockOnTime waits for the chip to pass a fence by writing "interrupt here" over the
// fence's commands and sleeping on an event the interrupt sets. When the chip turns out to be near
// already it takes that back and watches the chip's time instead; but the chip may have read it, and
// then the event is set later, during the next wait, which returns at once: nothing looks at the time
// again. The library then believes the chip far ahead and writes commands over ones not read yet.
// The emulator stopped on them again and again (boot107 to boot109, its record in the ring: a wait
// for fence 161c9 over at 161b9), and a console can freeze the same way.
//
// This one watches the time only, giving the game's thread the processor meanwhile.

#include <xtl.h>

#include "openrac/xbox_gs.h"

extern void __stdcall d3d_block_on_time(DWORD time, DWORD flags) __asm__("__ZN3D3D11BlockOnTimeEmm@8");
extern DWORD __stdcall d3d_set_fence(DWORD flags) __asm__("__ZN3D3D8SetFenceEm@4");
extern BYTE *d3d_device __asm__("__ZN3D3D9g_pDeviceE");

/* The device's fields the library's own function reads (its code: 0x30, the next fence's time;
 * 0x34, where the chip writes the time of the last it passed). */
#define D3D_TIME(d) (*(volatile DWORD *)((d) + 0x30))
#define D3D_CHIP_TIME(d) (**(volatile DWORD *volatile *)((d) + 0x34))

volatile LONG openrac_xbox_chip_waits, openrac_xbox_chip_wait_ms;

static int passed(BYTE *d, DWORD time) {
    const DWORD now = D3D_TIME(d);
    return now - time >= now - D3D_CHIP_TIME(d);
}

static void __stdcall block_on_time(DWORD time, DWORD flags) {
    BYTE *d = d3d_device;
    DWORD t0;
    int i;
    (void)flags;
    if (passed(d, time))
        return;
    if (D3D_TIME(d) == time)
        d3d_set_fence(0); /* not in the ring yet: put there, and the chip told */
    ++openrac_xbox_chip_waits;
    for (i = 0; i < 200; ++i) {
        if (passed(d, time))
            return;
        __asm__ __volatile__("pause");
    }
    t0 = GetTickCount();
    while (!passed(d, time))
        Sleep(1);
    openrac_xbox_chip_wait_ms += (LONG)(GetTickCount() - t0);
}

/* Before the device is made: the library's function begins with a jump to the one above. */
void openrac_xbox_d3d_wait_install(void) {
    BYTE *at = (BYTE *)(void *)d3d_block_on_time;
    const DWORD to = (DWORD)(void *)block_on_time - ((DWORD)at + 5);
    DWORD cr0;
    /* The game runs in the processor's kernel mode: the pages' write protection is let off. */
    __asm__ __volatile__("cli; movl %%cr0, %0" : "=r"(cr0));
    __asm__ __volatile__("movl %0, %%cr0" : : "r"(cr0 & ~0x10000u));
    at[0] = 0xE9;
    *(DWORD *)(at + 1) = to;
    __asm__ __volatile__("movl %0, %%cr0; wbinvd; sti" : : "r"(cr0));
}
