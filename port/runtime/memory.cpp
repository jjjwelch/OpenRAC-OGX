// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Game memory, the Memory class that openrac/memory.h declares. The whole 32-bit address space is
// reserved so that any game address is base + address, with no check and no branch; only the
// regions in guest.h's map are backed by pages. Main RAM is one shared object mapped three times
// (cached, uncached, uncached-accelerated), so a write through one alias is read through the
// others, as on the console. Where the system cannot alias pages, only the cached view is mapped.
//
// Each system maps it its own way: placeholders on Windows, a memfd or POSIX shared memory object
// on Linux, Android and macOS, and vm_remap on iOS.
//
// Sources for the (documented) facts: Microsoft's VirtualAlloc2 and MapViewOfFile3 pages and
// Apple's vm_remap page.

#include "openrac/memory.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "common/log.h"

#if defined(OPENRAC_XBOX)
#include "openrac/xbox_sys.h"
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(OPENRAC_IOS)
#include <mach/mach.h>
#include <mach/vm_map.h>
#endif
#if defined(__ANDROID__)
#include <sys/syscall.h>
#endif
#endif

// guest.h's globals for C: the reservation's base and main RAM's size, set once by Memory::create
// before the game runs.
extern "C" {
#if !defined(OPENRAC_XBOX)
std::uint8_t* openrac_guest_base = nullptr;
#endif
std::uint32_t openrac_guest_ram_size = GUEST_RAM_SIZE;
}

namespace openrac::runtime {
namespace {

constexpr std::uint64_t kReservation = 0x100000000ull;  // 4 GB: every gaddr

// A region of game memory backed by pages of its own.
struct Region {
    gaddr address;       // Its first game address.
    std::uint32_t size;  // Its size in bytes, before rounding up to whole pages.
    bool saved = true;   // True when it is in a snapshot and cleared with the rest.
};

// Everything but main RAM and its aliases, which are mapped separately.
constexpr Region kPlainRegions[] = {
    {GUEST_EE_REGS, GUEST_EE_REGS_SIZE},
    {GUEST_VU_MEM, GUEST_VU_MEM_SIZE},
    {GUEST_GS_REGS, GUEST_GS_REGS_SIZE},
    {GUEST_SCRATCHPAD, GUEST_SCRATCHPAD_SIZE},
    {GUEST_PORT, GUEST_PORT_SIZE},
    {GUEST_PORT_LOW, GUEST_PORT_LOW_SIZE},
    {GUEST_PORT_WORLDS, GUEST_PORT_WORLDS_SIZE, false},
};

// The three game addresses main RAM is seen at: cached, uncached and uncached-accelerated.
constexpr gaddr kRamViews[] = {GUEST_RAM, GUEST_RAM_UNCACHED, GUEST_RAM_UNCACHED_ACCEL};

// The process's one game memory, made by Memory::create and never freed. Set once by create on the
// main thread before the game runs; read by get on any thread and by the crash handler.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): Memory::get's one instance, reached by the crash handler and by C entry points that carry no pointer (11.4)
Memory* g_memory = nullptr;

// Returns the unit a region is mapped in: the allocation granularity on Windows, the page size
// elsewhere.
std::uint32_t page_size() {
#if defined(OPENRAC_XBOX)
    return 4096;
#elif defined(_WIN32)
    SYSTEM_INFO info;

    GetSystemInfo(&info);
    return info.dwAllocationGranularity;  // views and placeholders split at 64 KB
#else
    return static_cast<std::uint32_t>(sysconf(_SC_PAGESIZE));
#endif
}

// Returns `size` rounded up to a whole number of `page`s.
std::uint32_t round_up(std::uint32_t size, std::uint32_t page) {
    return (size + page - 1) / page * page;
}

}  // namespace

#if defined(OPENRAC_XBOX)

// The original Xbox: a 32-bit, 2 GB user address space, so there is no 4 GB reservation. Game
// memory is placed at a fixed base; each region of guest.h's map is at base + its game address.
// Measured on hardware (docs/port/XBOX.md): addresses from 0x04000000 up are free when the title
// starts, the low ones are not.
//
// Main RAM must be seen at its uncached addresses too (0x20000000, 0x30000000): the game reads and
// writes through them. The Xbox has no call that maps pages twice, but a title runs with the
// kernel's privileges, so main RAM is one physically contiguous, 4 MB aligned block mapped by
// 4 MB pages written straight into the page directory, once per view: no page tables, no memory
// spent, and a write through one view is read through the others. The kernel uses 4 MB pages for
// its own memory, so the processor has them turned on.
namespace {
constexpr std::uintptr_t kXboxGuestBase = OPENRAC_XBOX_GUEST_BASE;
// The page directory as the Xbox kernel maps it (ntos/i386.h, PDE_BASE).
constexpr std::uintptr_t kXboxPdeBase = 0xC0300000u;
constexpr std::uint32_t kLargePage = 0x400000u;
// Present, writable, accessed, dirty, 4 MB page.
constexpr std::uint32_t kLargePageFlags = 0x001u | 0x002u | 0x020u | 0x040u | 0x080u;

// The regions whose pages are committed on first touch: the port's, which hold the game stack and
// statics (a few KB used) and the imported moby classes of mods (none on the Xbox yet).
constexpr gaddr kOnDemand[][2] = {
    {GUEST_PORT, GUEST_PORT_SIZE},
    {GUEST_PORT_LOW, GUEST_PORT_LOW_SIZE},
    {GUEST_PORT_WORLDS, GUEST_PORT_WORLDS_SIZE},
};
// The unit committed at a time: the system's allocation granularity.
constexpr std::uint32_t kOnDemandChunk = 0x10000u;

bool on_demand(gaddr address) {
    for (const auto& r : kOnDemand) {
        if (address == r[0]) {
            return true;
        }
    }
    return false;
}

// Commits `size` bytes at `at`, read and write. False when the system places them elsewhere.
bool commit_at(std::uint8_t* at, std::uint32_t size) {
    void* p = VirtualAlloc(at, size, XBOX_MEM_RESERVE | XBOX_MEM_COMMIT, XBOX_PAGE_READWRITE);

    if (p != nullptr && p != at) {
        VirtualFree(p, 0, XBOX_MEM_RELEASE);
        return false;
    }

    return p == at;
}

// Maps `count` 4 MB frames of physical memory at `at` with 4 MB pages. The address range is reserved first so the system hands none of it out. False when the
// range is taken or a directory entry is already in use.
bool map_large_pages(std::uintptr_t at, const std::uint32_t* frames, std::uint32_t count) {
    const std::uint32_t size = count * kLargePage;

    // The memory manager keeps the range for the title.
    if (VirtualAlloc(reinterpret_cast<void*>(at), size, XBOX_MEM_RESERVE, XBOX_PAGE_READWRITE)
        != reinterpret_cast<void*>(at)) {
        return false;
    }

    volatile std::uint32_t* pde = reinterpret_cast<volatile std::uint32_t*>(kXboxPdeBase) + (at >> 22);

    // An entry already present holds a page table the system made: nothing is overwritten.
    for (std::uint32_t i = 0; i < count; ++i) {
        if ((pde[i] & 1u) != 0) {
            return false;
        }
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        pde[i] = frames[i] | kLargePageFlags;
    }

    // The processor forgets the old translations.
    std::uint32_t cr3 = 0;
    __asm__ __volatile__("movl %%cr3, %0\n\tmovl %0, %%cr3" : "=r"(cr3) : : "memory");
    return true;
}
// What the graphics chip can be given (contiguous memory) comes from the first 64 MB only, whatever
// the console has: the kernel's limit, and where main RAM used to be placed, half of it (boot110:
// 16 MB free and not one piece of it for Novalis's scenery).
constexpr std::uint32_t kChipMemoryEnd = 0x04000000u;
constexpr std::uint32_t kPage = 4096u;

// Finds `count` 4 MB frames above the first 64 MB and keeps them for the title for good: ordinary
// pages are asked for until few are left, the whole frames among them kept, the rest given back.
// False (all given back) when there are not that many.
bool take_high_frames(std::uint32_t* frames, std::uint32_t count) {
    constexpr std::uint32_t kChunk = 0x10000u;
    constexpr std::uint32_t kFrames = 32;  // of 128 MB
    constexpr std::uint32_t kPagesAFrame = kLargePage / kPage;
    constexpr std::uint32_t kReserve = 0x07000000u;

    // A stock 64 MB console has nothing above the chip's 64 MB. The search holds almost
    // every free page until 1 MB is left, which is what ran the game out of memory
    // before the first movie.
    xbox_memory_status total{};
    total.length = sizeof total;
    GlobalMemoryStatus(&total);
    if (total.total_phys <= kChipMemoryEnd) {
        return false;
    }
    // Clear of game memory's views and of the port's regions.
    auto* hold = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, kReserve, XBOX_MEM_RESERVE | XBOX_MEM_TOP_DOWN, XBOX_PAGE_READWRITE)
    );

    if (hold == nullptr) {
        return false;
    }

    // The system's page tables for the range come first and together: made as the range fills, one
    // for each 4 MB of it, they left a hole in every frame.
    for (std::uint32_t at = 0; at < kReserve; at += kLargePage) {
        VirtualAlloc(hold + at, kPage, XBOX_MEM_COMMIT, XBOX_PAGE_READWRITE);
    }

    std::uint32_t held[kFrames] = {};
    std::uint32_t end = 0;

    for (; end + kChunk <= kReserve; end += kChunk) {
        xbox_memory_status m{};
        m.length = sizeof m;
        GlobalMemoryStatus(&m);

        if (m.avail_phys < 0x100000u || VirtualAlloc(hold + end, kChunk, XBOX_MEM_COMMIT, XBOX_PAGE_READWRITE) == nullptr) {
            break;
        }

        for (std::uint32_t i = 0; i < kChunk; i += kPage) {
            const std::uint32_t frame = MmGetPhysicalAddress(hold + end + i) / kLargePage;

            if (frame < kFrames) {
                ++held[frame];
            }
        }
    }

    bool keep[kFrames] = {};
    std::uint32_t found = 0;

    for (std::uint32_t f = kFrames; f-- > kChipMemoryEnd / kLargePage && found < count;) {
        if (held[f] == kPagesAFrame) {
            keep[f] = true;
            frames[found++] = f * kLargePage;
        }
    }

    const bool enough = found == count;

    // What is not kept goes back a page at a time; the kept pages stay the reservation's. The high
    // ones first: the system hands pages out in the order they came back, and what it hands out
    // from below 64 MB the chip goes without.
    for (const bool high : {true, false}) {
        for (std::uint32_t at = 0; at < end; at += kPage) {
            const std::uint32_t frame = MmGetPhysicalAddress(hold + at) / kLargePage;

            // Given back in the first pass.
            if (frame == 0 && !high && held[0] == 0) {
                continue;
            }

            if ((frame >= kChipMemoryEnd / kLargePage) == high && (!enough || frame >= kFrames || !keep[frame])) {
                VirtualFree(hold + at, kPage, XBOX_MEM_DECOMMIT);
            }
        }
    }

    // Where ordinary memory comes from now, for the log.
    void* sample = VirtualAlloc(nullptr, kPage, XBOX_MEM_RESERVE | XBOX_MEM_COMMIT, XBOX_PAGE_READWRITE);
    const std::uint32_t next = sample != nullptr ? MmGetPhysicalAddress(sample) : 0;

    if (sample != nullptr) {
        VirtualFree(sample, 0, XBOX_MEM_RELEASE);
    }

    if (!enough) {
        VirtualFree(hold, 0, XBOX_MEM_RELEASE);
    }

    std::string pages;

    for (const std::uint32_t h : held) {
        pages += std::format("{} ", h);
    }

    log::info(
        "game memory: {} MB held to look for room above 64 MB, {} whole 4 MB frames found (pages in each: {}); the next page comes from {:#x}",
        end >> 20,
        found,
        pages,
        next
    );
    return enough;
}
}  // namespace

// Commits the chunk holding host address `at` when it lies in a region committed on first touch.
// Called by the fault handler (xbox/platform/console.c) on an access violation; returns 1 when the
// access can be retried.
extern "C" int openrac_xbox_commit_guest_page(std::uintptr_t at) {
    for (const auto& r : kOnDemand) {
        const std::uintptr_t start = kXboxGuestBase + r[0];
        if (at >= start && at < start + r[1]) {
            void* chunk = reinterpret_cast<void*>(at & ~static_cast<std::uintptr_t>(kOnDemandChunk - 1));
            return VirtualAlloc(chunk, kOnDemandChunk, XBOX_MEM_COMMIT, XBOX_PAGE_READWRITE) == chunk ? 1 : 0;
        }
    }
    return 0;
}

// For a debugger: which of main RAM's 8192 pages the game goes to. The first call maps them one by one
// in place of the 4 MB pages; each call forgets which have been read or written since the last. The
// processor marks an entry of the table returned as its page is read (0x20) or written (0x40). What a
// level leaves alone from its load on is what another use could be found for.
extern "C" std::uint32_t* openrac_xbox_ram_watch(void) {
    static std::uint32_t* table = nullptr;
    volatile std::uint32_t* pde = reinterpret_cast<volatile std::uint32_t*>(kXboxPdeBase);
    constexpr std::uint32_t kCount = GUEST_RAM_SIZE / kLargePage;

    if (table == nullptr) {
        table = static_cast<std::uint32_t*>(
            MmAllocateContiguousMemoryEx(kCount * kPage, 0, 0xFFFFFFFFu, kPage, XBOX_PAGE_READWRITE)
        );
        if (table == nullptr) {
            return nullptr;
        }
        const volatile std::uint32_t* large = pde + ((kXboxGuestBase + GUEST_RAM) >> 22);
        for (std::uint32_t i = 0; i < kCount * 1024; ++i) {
            table[i] = (large[i / 1024] & ~(kLargePage - 1)) + (i % 1024) * kPage + 3u;
        }
        for (const std::uint32_t view : {GUEST_RAM, GUEST_RAM_UNCACHED, GUEST_RAM_UNCACHED_ACCEL}) {
            for (std::uint32_t i = 0; i < kCount; ++i) {
                pde[((kXboxGuestBase + view) >> 22) + i] = MmGetPhysicalAddress(table + i * 1024) | 3u;
            }
        }
    }
    for (std::uint32_t i = 0; i < kCount * 1024; ++i) {
        table[i] &= ~0x60u;
    }

    std::uint32_t cr3 = 0;
    __asm__ __volatile__("movl %%cr3, %0\n\tmovl %0, %%cr3" : "=r"(cr3) : : "memory");
    return table;
}

void Memory::map_all() {
    m_base = reinterpret_cast<std::uint8_t*>(kXboxGuestBase);

    // Nothing here calls it: kept for the debugger.
    [[maybe_unused]] static auto* volatile kept = &openrac_xbox_ram_watch;

    // Main RAM: physically contiguous and 4 MB aligned, anywhere in the console's memory.
    const std::uint32_t ram_bytes = round_up(m_ram_size, kLargePage);
    const std::uint32_t count = ram_bytes / kLargePage;
    std::array<std::uint32_t, 32> frames{};

    // Above what the chip can be given, when the console has it.
    if (count > frames.size() || !take_high_frames(frames.data(), count)) {
        xbox_memory_status mem{};
        mem.length = sizeof mem;
        GlobalMemoryStatus(&mem);

        void* block = nullptr;
        // Stock 64 MB: the top half, so the bottom stays one run the chip can still be given.
        // Anywhere in the chip's 64 MB if that half is already taken.
        if (mem.total_phys <= kChipMemoryEnd && ram_bytes <= kChipMemoryEnd / 2) {
            block = MmAllocateContiguousMemoryEx(
                ram_bytes, kChipMemoryEnd - ram_bytes, kChipMemoryEnd - 1, kLargePage, XBOX_PAGE_READWRITE
            );
        }
        if (block == nullptr && mem.total_phys > kChipMemoryEnd) {
            block = MmAllocateContiguousMemoryEx(ram_bytes, kChipMemoryEnd, 0xFFFFFFFFu, kLargePage, XBOX_PAGE_READWRITE);
        }
        if (block == nullptr) {
            const std::uint32_t highest = mem.total_phys <= kChipMemoryEnd ? kChipMemoryEnd - 1 : 0xFFFFFFFFu;
            block = MmAllocateContiguousMemoryEx(ram_bytes, 0, highest, kLargePage, XBOX_PAGE_READWRITE);
        }

        // Without main RAM the game cannot run.
        if (block == nullptr || count > frames.size()) {
            log::fatalf("could not allocate {} MB of contiguous memory for game RAM", ram_bytes >> 20);
        }

        for (std::uint32_t i = 0; i < count; ++i) {
            frames[i] = MmGetPhysicalAddress(block) + i * kLargePage;
        }
    }

    const std::uint32_t physical = frames[0];

    // The cached view and the two uncached ones see the same memory.
    for (const std::uint32_t view : {GUEST_RAM, GUEST_RAM_UNCACHED, GUEST_RAM_UNCACHED_ACCEL}) {
        // Without any one view the game cannot run.
        if (!map_large_pages(kXboxGuestBase + view, frames.data(), count)) {
            log::fatalf("could not map game RAM at {:#x}", kXboxGuestBase + view);
        }
    }

    // Each plain region is at base + its address. The port's three large ones are only reserved:
    // their pages are committed as the game first touches them (openrac_xbox_commit_guest_page,
    // called by the fault handler), since a level uses a few KB of their 32 MB.
    for (const Region& r : kPlainRegions) {
        const std::uint32_t size = round_up(r.size, page_size());
        const bool ok = on_demand(r.address)
            ? VirtualAlloc(m_base + r.address, size, XBOX_MEM_RESERVE, XBOX_PAGE_READWRITE) == m_base + r.address
            : commit_at(m_base + r.address, size);

        // Without any one of them the game cannot run.
        if (!ok) {
            log::fatalf("could not set up game memory at {:#x}", r.address);
        }
    }

    // The views must agree: a word written through the cached one is read through the others.
    volatile std::uint32_t* cached = reinterpret_cast<volatile std::uint32_t*>(m_base + GUEST_RAM + 0x100000u);
    volatile std::uint32_t* uncached = reinterpret_cast<volatile std::uint32_t*>(m_base + GUEST_RAM_UNCACHED + 0x100000u);
    volatile std::uint32_t* accel = reinterpret_cast<volatile std::uint32_t*>(m_base + GUEST_RAM_UNCACHED_ACCEL + 0x100000u);

    *cached = 0x5241C131u;
    if (*uncached != 0x5241C131u || *accel != 0x5241C131u) {
        log::fatalf("game RAM's views disagree (physical {:#x})", physical);
    }
    *cached = 0;
    std::memset(m_base + GUEST_RAM, 0, m_ram_size);
    log::info(
        "game memory: base {:#x}, RAM {} MB at physical {:#x}, cached and uncached views agree",
        kXboxGuestBase, ram_bytes >> 20, physical
    );

    m_aliases = true;
}

#elif defined(_WIN32)

namespace {

// VirtualAlloc2 and MapViewOfFile3 (Windows 10 1803) are looked up at run
// time so the port still starts, without the aliases, on older systems.
using VirtualAlloc2Fn =
    PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(
    HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG
);

// Reserves the 4 GB as one placeholder, maps `ram_size` bytes of main RAM as one section at its
// three views and commits the plain regions; sets `base_out` to the reservation. False when the
// system lacks the calls or any step fails; what it already reserved is not released.
bool map_with_placeholders(std::uint8_t** base_out, std::uint32_t ram_size) {
    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");

    // VirtualAlloc2 and MapViewOfFile3 are exported by kernelbase.dll (documented).
    if (kernelbase == nullptr) {
        return false;
    }

    auto virtual_alloc2 =
        reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kernelbase, "VirtualAlloc2"));
    auto map_view3 =
        reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kernelbase, "MapViewOfFile3"));

    // A Windows before 10 1803 has neither.
    if (virtual_alloc2 == nullptr || map_view3 == nullptr) {
        return false;
    }

    auto* base = static_cast<std::uint8_t*>(virtual_alloc2(
        nullptr,
        nullptr,
        kReservation,
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
        PAGE_NOACCESS,
        nullptr,
        0
    ));

    // No room for 4 GB of address space: map_all's fallback tries the plain reservation.
    if (base == nullptr) {
        return false;
    }

    const std::uint32_t page = page_size();

    // Splits the placeholder so that each region is a placeholder of its own; called right here, on
    // this thread.
    auto carve = [&](gaddr address, std::uint32_t size) {
        return VirtualFree(base + address, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
    };
    HANDLE ram =
        CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, ram_size, nullptr);

    // Main RAM is a section in the paging file, so its views share pages.
    if (ram == nullptr) {
        return false;
    }

    // Each view replaces its own placeholder with a view of the one section.
    for (gaddr view : kRamViews) {
        // A view that fails to map fails the whole attempt.
        if (!carve(view, ram_size)
            || map_view3(
                   ram,
                   GetCurrentProcess(),
                   base + view,
                   0,
                   ram_size,
                   MEM_REPLACE_PLACEHOLDER,
                   PAGE_READWRITE,
                   nullptr,
                   0
               ) == nullptr) {
            return false;
        }
    }

    // The plain regions are private pages, each committed in its own placeholder.
    for (const Region& r : kPlainRegions) {
        const std::uint32_t size = round_up(r.size, page);

        // A region that fails to commit fails the whole attempt.
        if (!carve(r.address, size)
            || virtual_alloc2(
                   GetCurrentProcess(),
                   base + r.address,
                   size,
                   MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                   PAGE_READWRITE,
                   nullptr,
                   0
               ) == nullptr) {
            return false;
        }
    }

    *base_out = base;

    return true;
}

}  // namespace

// Windows: maps game memory with placeholders, so main RAM has its aliases, or without them on
// systems before 10 1803. Ends the program when the memory cannot be had.
void Memory::map_all() {
    // Placeholders give main RAM its aliases.
    if (map_with_placeholders(&m_base, m_ram_size)) {
        m_aliases = true;
        return;
    }

    // Without placeholders: no aliases, every region committed on its own.
    m_base =
        static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kReservation, MEM_RESERVE, PAGE_NOACCESS));

    // Without the 4 GB the game cannot run.
    if (m_base == nullptr) {
        log::fatal("could not reserve 4 GB of address space for game memory");
    }

    const std::uint32_t page = page_size();

    // Main RAM is committed at its cached view only.
    if (VirtualAlloc(m_base + GUEST_RAM, m_ram_size, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
        log::fatal("could not commit game RAM");
    }

    // Each plain region is committed in the reservation.
    for (const Region& r : kPlainRegions) {
        // Without any one of them the game cannot run.
        if (VirtualAlloc(m_base + r.address, round_up(r.size, page), MEM_COMMIT, PAGE_READWRITE)
            == nullptr) {
            log::fatalf("could not commit game memory at {:#x}", r.address);
        }
    }

    m_aliases = false;
    log::warn(
        "this Windows has no memory placeholders (before 10 1803): uncached RAM addresses "
        "are not mapped"
    );
}

#else  // POSIX

namespace {

#if !defined(OPENRAC_IOS)
// Returns a descriptor of an anonymous shared memory object for main RAM, or -1 when none can be
// made. The caller sizes it, maps it and closes it.
int ram_object() {
#if defined(__ANDROID__) && __ANDROID_API__ < 30
    // bionic declares memfd_create from API 30; the kernel call is older (Linux 3.17).
    return static_cast<int>(syscall(__NR_memfd_create, "openrac-ram", 0));
#elif defined(__linux__)
    // A memfd has no name in the file system to clean up.
    return memfd_create("openrac-ram", 0);
#else
    // macOS and the other Unixes: a POSIX shared memory object, named for this process.
    char name[64];

    std::snprintf(name, sizeof name, "/openrac-ram-%d", static_cast<int>(getpid()));
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);

    // The name is removed at once: the descriptor keeps the object alive, and no other process
    // can open it.
    if (fd >= 0) {
        shm_unlink(name);
    }

    return fd;
#endif
}

#endif

// Maps `size` bytes, read and write, at `at` over what is there: the shared object `fd` from its
// start, or private zeroed pages when `fd` is -1. False when the system places it anywhere else.
bool map_fixed(std::uint8_t* at, std::size_t size, int fd) {
    // A shared mapping is what lets the views alias; a private one is plain memory.
#if UINTPTR_MAX == 0xFFFFFFFFu && defined(MAP_FIXED_NOREPLACE)
    // A 32-bit host has no reservation to map into: the address must be free, and nothing the
    // process has mapped there is replaced.
    const int fixed = MAP_FIXED_NOREPLACE;
#else
    const int fixed = MAP_FIXED;
#endif
    const int flags =
        fd >= 0 ? (MAP_SHARED | fixed) : (MAP_PRIVATE | MAP_ANONYMOUS | fixed);
    const void* p = mmap(at, size, PROT_READ | PROT_WRITE, flags, fd, 0);

    return p == at;
}

// Reserves the 4 GB without backing and returns its start. Ends the program when the address space
// cannot be had.
std::uint8_t* reserve() {
#if UINTPTR_MAX == 0xFFFFFFFFu
    // A 32-bit host (a test build that stands in for the original Xbox, port/xbox/README.md) has no
    // 4 GB to reserve: each region is mapped on its own at a fixed base + its address, where the
    // address space is free (map_fixed does not replace anything).
    return reinterpret_cast<std::uint8_t*>(0x10000000u);
#endif
    // PROT_NONE and MAP_NORESERVE: address space only, so an unmapped address faults.
    void* reserved =
        mmap(nullptr, kReservation, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    // Without the 4 GB the game cannot run.
    if (reserved == MAP_FAILED) {
        log::fatal("could not reserve 4 GB of address space for game memory");
    }

    return static_cast<std::uint8_t*>(reserved);
}

#if defined(OPENRAC_IOS)
// Maps `ram_size` bytes of main RAM into the reservation at `base`, with its uncached views as
// second mappings of the same pages. Returns true: the aliases are always made. Ends the program
// when main RAM or an alias cannot be mapped.
bool map_ram(std::uint8_t* base, std::uint32_t ram_size) {
    // iOS's sandbox has no POSIX shared-memory namespace. Remap the same anonymous pages
    // into the console's cached and uncached views without creating a file or copying its RAM.
    if (!map_fixed(base + GUEST_RAM, ram_size, -1)) {
        log::fatal("could not map game RAM");
    }

    // Each uncached view becomes a second mapping of the cached view's pages.
    for (const gaddr view : kRamViews) {
        // The cached view is the source, mapped above.
        if (view == GUEST_RAM) {
            continue;
        }

        vm_address_t destination = reinterpret_cast<vm_address_t>(base + view);
        vm_prot_t current = VM_PROT_NONE;
        vm_prot_t maximum = VM_PROT_NONE;

        const kern_return_t result = vm_remap(
            mach_task_self(),
            &destination,
            ram_size,
            0,
            VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
            mach_task_self(),
            reinterpret_cast<vm_address_t>(base + GUEST_RAM),
            false,
            &current,
            &maximum,
            VM_INHERIT_NONE
        );

        // With its copy argument false, vm_remap shares the pages rather than copying them
        // (documented: vm_remap). Without the alias the game cannot run.
        if (result != KERN_SUCCESS) {
            log::fatalf("could not alias game RAM: {}", result);
        }
    }

    return true;
}
#else
// Maps `ram_size` bytes of main RAM into the reservation at `base`: one shared object at its three
// views where the system can, or private pages at its cached view only. Returns whether the
// aliases were made. Ends the program when main RAM cannot be mapped at all.
bool map_ram(std::uint8_t* base, std::uint32_t ram_size) {
    bool aliases = false;
    const int fd = ram_object();

    // The object is sized to main RAM, then mapped at each view.
    if (fd >= 0 && ftruncate(fd, ram_size) == 0) {
        aliases = true;

        // Each view maps the same object.
        for (const gaddr view : kRamViews) {
            // One view that fails drops the aliases; the cached view is mapped again below.
            if (!map_fixed(base + view, ram_size, fd)) {
                aliases = false;
                break;
            }
        }
    }

    // The mappings keep the object alive; the descriptor is no longer needed.
    if (fd >= 0) {
        close(fd);
    }

    // No aliases: main RAM is private pages at its cached view only.
    if (!aliases) {
        // Without main RAM the game cannot run.
        if (!map_fixed(base + GUEST_RAM, ram_size, -1)) {
            log::fatal("could not map game RAM");
        }

        log::warn("main RAM could not be aliased: uncached RAM addresses are not mapped");
    }

    return aliases;
}
#endif

// Maps each plain region into the reservation at `base` as private pages. Ends the program when one
// cannot be mapped.
void map_plain_regions(std::uint8_t* base) {
    const std::uint32_t page = page_size();

    // Each plain region is private pages.
    for (const Region& r : kPlainRegions) {
        // Without any one of them the game cannot run.
        if (!map_fixed(base + r.address, round_up(r.size, page), -1)) {
            log::fatalf("could not map game memory at {:#x}", r.address);
        }
    }
}

}  // namespace

// POSIX: reserves the 4 GB without backing and maps main RAM, its aliases where it can, and the
// plain regions into it. Ends the program when the memory cannot be had.
void Memory::map_all() {
    m_base = reserve();
    m_aliases = map_ram(m_base, m_ram_size);
    map_plain_regions(m_base);
}

#endif

Memory& Memory::create(std::uint32_t ram_size) {
    // Main RAM is the console's size or the expanded size, nothing else.
    if (ram_size != GUEST_RAM_SIZE && ram_size != GUEST_RAM_EXPANDED_SIZE) {
        log::fatalf("game RAM size {:#x} is outside the supported range", ram_size);
    }

    // A second call returns the memory made by the first, which has to agree on the size.
    if (g_memory != nullptr) {
        // The reservation cannot be remade with another size.
        if (g_memory->m_ram_size != ram_size) {
            log::fatal("game memory was already created with a different RAM size");
        }

        return *g_memory;
    }

    // The base is published to C only once everything is mapped.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): never freed, game memory lives until the process ends
    g_memory = new Memory();
    g_memory->m_ram_size = ram_size;
    g_memory->map_all();
#if !defined(OPENRAC_XBOX)
    openrac_guest_base = g_memory->m_base;
#endif
    openrac_guest_ram_size = ram_size;
    g_memory->clear();

    return *g_memory;
}

Memory& Memory::get() {
    // Memory::create has to run first.
    if (g_memory == nullptr) {
        log::fatal("game memory used before Memory::create");
    }

    return *g_memory;
}

bool Memory::mapped(gaddr address, std::size_t size) const {
    const std::uint64_t begin = address;
    const std::uint64_t end = begin + size;

    auto inside = [&](gaddr at, std::uint32_t length) {
        return begin >= at && end <= static_cast<std::uint64_t>(at) + length;
    };

    // Main RAM at its cached view is always mapped.
    if (inside(GUEST_RAM, m_ram_size)) {
        return true;
    }

    // The uncached views are mapped only when the aliases are.
    if (m_aliases
        && (inside(GUEST_RAM_UNCACHED, m_ram_size)
            || inside(GUEST_RAM_UNCACHED_ACCEL, m_ram_size))) {
        return true;
    }

    // Then the plain regions.
    for (const Region& r : kPlainRegions) {
        // A range is mapped only when one region holds the whole of it.
        if (inside(r.address, r.size)) {
            return true;
        }
    }

    return false;
}

std::span<std::uint8_t> Memory::bytes(gaddr address, std::size_t size) {
    // A range outside the backed regions would fault on use; it is reported here instead.
    if (!mapped(address, size)) {
        log::fatalf("game memory {:#010x}+{:#x} is not mapped", address, size);
    }

    return {m_base + address, size};
}

void Memory::clear() {
    std::memset(m_base + GUEST_RAM, 0, m_ram_size);

    // Then the plain regions.
    for (const Region& r : kPlainRegions) {
        // A region kept out of snapshots (the port's worlds) keeps its contents too.
        if (r.saved) {
#if defined(OPENRAC_XBOX)
            // A region committed on first touch gives its pages back instead: they come back
            // zeroed, and the memory is free in the meantime.
            if (on_demand(r.address)) {
                VirtualFree(m_base + r.address, round_up(r.size, page_size()), XBOX_MEM_DECOMMIT);
                continue;
            }
#endif
            std::memset(m_base + r.address, 0, r.size);
        }
    }

    // The game stack starts empty again.
    openrac_guest_sp = GUEST_STACK_TOP;
}

std::size_t Memory::snapshot_size() {
    std::size_t size = openrac_guest_ram_size;

    // Main RAM, then each region a snapshot keeps; the sizes are not rounded to pages.
    for (const Region& r : kPlainRegions) {
        size += r.saved ? r.size : 0;
    }

    return size;
}

bool Memory::save_snapshot(std::span<std::uint8_t> out) const {
    // The buffer has to be exactly snapshot_size().
    if (out.size() != snapshot_size()) {
        return false;
    }

    std::size_t at = 0;

    std::memcpy(out.data() + at, m_base + GUEST_RAM, m_ram_size);
    at += m_ram_size;

    // The saved regions follow main RAM in kPlainRegions' order.
    for (const Region& r : kPlainRegions) {
        // A region kept out of snapshots is skipped.
        if (r.saved) {
            std::memcpy(out.data() + at, m_base + r.address, r.size);
            at += r.size;
        }
    }

    return true;
}

namespace {

// What this process allocated after a snapshot was taken, copied out before the snapshot overwrites
// it: the strings and statics past the snapshot's ends, and the static sites below its start.
struct Tails {
    std::vector<std::uint8_t> strings;       // From the snapshot's strings_end.
    std::vector<std::uint8_t> statics;       // From the snapshot's statics_end.
    std::vector<std::uint8_t> static_sites;  // From this process's static_sites_begin.
};

// Returns whether every end, the snapshot's `saved` and this process's `current`, lies in its
// region. The strings and statics grow up from their region's start, the static sites down from
// its end.
bool allocation_states_fit(
    const openrac_guest_allocation_state& saved, const openrac_guest_allocation_state& current
) {
    return saved.strings_end >= GUEST_STRINGS
           && saved.strings_end <= GUEST_STRINGS + GUEST_STRINGS_SIZE
           && current.strings_end <= GUEST_STRINGS + GUEST_STRINGS_SIZE
           && saved.statics_end >= GUEST_STATICS
           && current.statics_end <= GUEST_STATICS + GUEST_STATICS_SIZE
           && saved.statics_end <= saved.static_sites_begin
           && current.statics_end <= current.static_sites_begin
           && current.static_sites_begin >= GUEST_STATICS
           && current.static_sites_begin <= GUEST_STATICS + GUEST_STATICS_SIZE
           && saved.static_sites_begin <= GUEST_STATICS + GUEST_STATICS_SIZE;
}

// Copies the tails out of game memory at `base`: what this process (`current`) allocated past the
// snapshot's (`saved`) ends, or below its static sites' start. They keep their addresses (guest.h
// says why). Throws std::bad_alloc when they cannot be held.
Tails copy_tails(
    const std::uint8_t* base,
    const openrac_guest_allocation_state& saved,
    const openrac_guest_allocation_state& current
) {
    const std::size_t strings_tail_size =
        saved.strings_end <= current.strings_end ? current.strings_end - saved.strings_end : 0;
    const std::size_t statics_tail_size =
        saved.statics_end <= current.statics_end ? current.statics_end - saved.statics_end : 0;
    const std::size_t static_sites_tail_size =
        current.static_sites_begin <= saved.static_sites_begin
            ? saved.static_sites_begin - current.static_sites_begin
            : 0;
    Tails tails{
        std::vector<std::uint8_t>(strings_tail_size),
        std::vector<std::uint8_t>(statics_tail_size),
        std::vector<std::uint8_t>(static_sites_tail_size),
    };

    // Each tail is copied out before the snapshot overwrites it.
    if (!tails.strings.empty()) {
        std::memcpy(tails.strings.data(), base + saved.strings_end, tails.strings.size());
    }

    // The statics' tail, the same way.
    if (!tails.statics.empty()) {
        std::memcpy(tails.statics.data(), base + saved.statics_end, tails.statics.size());
    }

    // The static sites' tail, the same way.
    if (!tails.static_sites.empty()) {
        std::memcpy(
            tails.static_sites.data(), base + current.static_sites_begin, tails.static_sites.size()
        );
    }

    return tails;
}

// Zeroes, in game memory at `base`, the space the snapshot (`saved`) had allocated and this process
// (`current`) has not, before the snapshot is copied in.
void zero_unallocated(
    std::uint8_t* base,
    const openrac_guest_allocation_state& saved,
    const openrac_guest_allocation_state& current
) {
    // The strings' space past this process's end.
    if (saved.strings_end > current.strings_end) {
        std::memset(base + current.strings_end, 0, saved.strings_end - current.strings_end);
    }

    // The statics' space, the same way.
    if (saved.statics_end > current.statics_end) {
        std::memset(base + current.statics_end, 0, saved.statics_end - current.statics_end);
    }

    // The static sites' space, the same way; they grow down.
    if (saved.static_sites_begin < current.static_sites_begin) {
        std::memset(
            base + saved.static_sites_begin,
            0,
            current.static_sites_begin - saved.static_sites_begin
        );
    }
}

// Copies the snapshot `in` into game memory at `base`, in save_snapshot's order: `ram_size` bytes
// of main RAM, then the regions a snapshot keeps.
void copy_regions_in(std::uint8_t* base, std::uint32_t ram_size, std::span<const std::uint8_t> in) {
    std::size_t at = 0;

    std::memcpy(base + GUEST_RAM, in.data() + at, ram_size);
    at += ram_size;

    // Then the regions, in the same order.
    for (const Region& r : kPlainRegions) {
        // Only the regions save_snapshot wrote are read back.
        if (r.saved) {
            std::memcpy(base + r.address, in.data() + at, r.size);
            at += r.size;
        }
    }
}

// Puts `tails` back in game memory at `base` where they were, over the snapshot's bytes, then zeroes
// again the static sites this process (`current`) added since the snapshot (`saved`).
void put_tails_back(
    std::uint8_t* base,
    const Tails& tails,
    const openrac_guest_allocation_state& saved,
    const openrac_guest_allocation_state& current
) {
    // The strings' tail at the snapshot's end.
    if (!tails.strings.empty()) {
        std::memcpy(base + saved.strings_end, tails.strings.data(), tails.strings.size());
    }

    // The statics' tail, the same way.
    if (!tails.statics.empty()) {
        std::memcpy(base + saved.statics_end, tails.statics.data(), tails.statics.size());
    }

    // The static sites' tail, the same way.
    if (!tails.static_sites.empty()) {
        std::memcpy(
            base + current.static_sites_begin, tails.static_sites.data(), tails.static_sites.size()
        );
    }

    // The static sites this process added since the snapshot are zeroed again, over the tail
    // put back above.
    if (saved.static_sites_begin > current.static_sites_begin) {
        std::memset(
            base + current.static_sites_begin,
            0,
            saved.static_sites_begin - current.static_sites_begin
        );
    }
}

}  // namespace

bool Memory::restore_snapshot(
    std::span<const std::uint8_t> in, const openrac_guest_allocation_state& allocations
) {
    // Reports a failed allocation of the tails as a failed restore.
    try {
        // The buffer has to be exactly snapshot_size().
        if (in.size() != snapshot_size()) {
            return false;
        }

        openrac_guest_allocation_state current{};

        openrac_guest_get_allocation_state(&current);

        // Every end, the snapshot's and this process's, has to lie in its region.
        if (!allocation_states_fit(allocations, current)) {
            return false;
        }

        // The tails are copied out, the space only the snapshot had is zeroed, the snapshot is
        // copied in and the tails go back over it.
        const Tails tails = copy_tails(m_base, allocations, current);

        zero_unallocated(m_base, allocations, current);
        copy_regions_in(m_base, m_ram_size, in);
        put_tails_back(m_base, tails, allocations, current);

        return true;
    } catch (const std::bad_alloc&) {
        // The tails could not be held; nothing was written yet.
        return false;
    }
}

bool Memory::contains(const void* host, gaddr* address) const {
    auto* p = static_cast<const std::uint8_t*>(host);

    // Any address in the reservation stands for a game address, mapped or not.
    if (p < m_base || p >= m_base + kReservation) {
        return false;
    }

    *address = static_cast<gaddr>(p - m_base);

    return true;
}

}  // namespace openrac::runtime
