// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The Xbox: the memory behind C++'s operator new and delete (xbox_main.cpp), with the middle sizes
// kept for reuse.
//
// malloc is the system heap's (RtlAllocateHeap). That heap hands the pages of a freed block of a
// few kilobytes back to the system and asks for them again on the next allocation of that size
// (RtlpFindAndCommitPages): the joint poses the game asks for, each a handful of vectors of a few
// kilobytes made and freed, spent up to a tenth of the game's thread there (boot47). Blocks from
// 2 KB to 64 KB are kept here instead, in lists by power-of-two size, a few of each, and handed out
// again; smaller and larger ones go to malloc as before (up to 512 KB were kept once: a 256 KB
// picture with its header then took 512).

#include <cstddef>
#include <cstdint>
#include <cstdlib>

extern "C" void __stdcall Sleep(unsigned long);

namespace {

constexpr std::uint32_t kHeader = 16;      // before each block: its class (keeps 16-byte alignment)
constexpr int kFirst = 11, kLast = 16;     // classes 2 KB .. 64 KB
// Blocks kept a class: more of the small ones, about 750 KB in all at most (memory is short).
constexpr int keep_of(int c) { return c <= 14 ? 12 : 4; }
constexpr std::uint32_t kDirect = 0;       // the block is malloc's own
constexpr std::uint32_t kAligned = 0xFFFFFFFEu;  // over-aligned: malloc's pointer kept before it

struct Free {
    Free* next;
};
Free* g_lists[kLast + 1];
int g_counts[kLast + 1];
volatile long g_lock;

// Sleep(1), not Sleep(0): Sleep(0) gives way only to threads of the same priority or higher, so a
// game thread waiting on a lock the picture's thread (below normal) held spun for ever, the
// picture's thread never ran again to let it go, and the whole Xbox froze (boot58-60: a level
// loading while the game allocated, the picture's thread writing a log line).
void lock() {
    int spins = 0;
    while (__sync_lock_test_and_set(&g_lock, 1) != 0) {
        Sleep(++spins < 4 ? 0 : 1);
    }
}

void unlock() {
    __sync_lock_release(&g_lock);
}

int class_of(std::size_t bytes) {
    const std::size_t need = bytes + kHeader;
    int c = kFirst;
    while (c <= kLast && (std::size_t{1} << c) < need) {
        ++c;
    }
    return c;
}

void* take(std::size_t bytes) {
    const std::size_t need = bytes + kHeader;
    if (need > 1024 && need <= (std::size_t{1} << kLast)) {
        const int c = class_of(bytes);
        lock();
        Free* f = g_lists[c];
        if (f != nullptr) {
            g_lists[c] = f->next;
            --g_counts[c];
        }
        unlock();
        auto* raw = reinterpret_cast<std::uint8_t*>(f);
        if (raw == nullptr) {
            raw = static_cast<std::uint8_t*>(std::malloc(std::size_t{1} << c));
            if (raw == nullptr) {
                return nullptr;
            }
        }
        *reinterpret_cast<std::uint32_t*>(raw) = static_cast<std::uint32_t>(c);
        return raw + kHeader;
    }
    auto* raw = static_cast<std::uint8_t*>(std::malloc(need));
    if (raw == nullptr) {
        return nullptr;
    }
    *reinterpret_cast<std::uint32_t*>(raw) = kDirect;
    return raw + kHeader;
}

void give(void* p) {
    if (p == nullptr) {
        return;
    }
    auto* raw = static_cast<std::uint8_t*>(p) - kHeader;
    const std::uint32_t c = *reinterpret_cast<std::uint32_t*>(raw);
    if (c == kAligned) {
        std::free(*reinterpret_cast<void**>(raw + 8));
        return;
    }
    if (c >= static_cast<std::uint32_t>(kFirst) && c <= static_cast<std::uint32_t>(kLast)) {
        lock();
        if (g_counts[c] < keep_of(static_cast<int>(c))) {
            auto* f = reinterpret_cast<Free*>(raw);
            f->next = g_lists[c];
            g_lists[c] = f;
            ++g_counts[c];
            unlock();
            return;
        }
        unlock();
    }
    std::free(raw);
}

}  // namespace

// What xbox_main.cpp's operator new and delete use in place of malloc and free.
extern "C" void* openrac_xbox_take(std::size_t bytes) {
    void* p = take(bytes);
    if (p == nullptr) {
        // Out of memory: what is kept goes back to the heap, and once more.
        lock();
        for (int c = kFirst; c <= kLast; ++c) {
            while (Free* f = g_lists[c]) {
                g_lists[c] = f->next;
                std::free(f);
            }
            g_counts[c] = 0;
        }
        unlock();
        p = take(bytes);
    }
    return p;
}

extern "C" void openrac_xbox_give(void* p) {
    give(p);
}
