// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/state.h>

#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
const char *guest_memory_pool_name = "Guest Memory";
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#elif defined(__SWITCH__)
// Horizon has no mmap/mprotect/POSIX signals. The guest's flat 4 GiB address
// space is represented by Vita3K's page table, while a low host-address pool is
// reserved with libnx virtmem. Neither svcMapPhysicalMemory (needs
// SystemResourceSize, which is 0 for hbloader apps) nor svcMapPhysicalMemoryUnsafe
// (the unsafe pool is unavailable in this memory config) can back it. Instead we
// commit pages by aliasing them, via svcMapMemory, out of a physically-backed
// pool carved from the newlib heap — the same primitive libnx's JIT uses.
// The Switch 2 skips the aliases: its GPU service registers only plain heap
// memory, so the page table points straight at the pool's own pages and guest
// mappings can be imported into Vulkan instead of double-buffered.
// Access-violation-driven features (fault-based lazy commit, GPU write-protection
// sync) are unavailable — memory is committed explicitly at allocation time.
#include <switch.h>
#ifdef BIT
#undef BIT
#endif
#ifdef BITL
#undef BITL
#endif
#include <malloc.h>
#include <unistd.h>
#include <vector>
extern "C" {
extern char *fake_heap_end;
}
#ifdef VITA3K_IDENTITY_MEMORY
// 32-bit build: a guest address is the host address. Atmosphère's "Vita layout"
// (a kernel patch for 32-bit processes named vita32*) moves the heap to
// 0x40000000-0x80000000 and the alias region to 0xC0000000, which leaves
// 0x80000000-0xBFFFFFFF free: the Vita's own user memory addresses (the eboot
// sits at 0x81000000). Guest memory lives there, backed by heap pages mapped
// in place with svcMapProcessCodeMemory, so guest code can run on the CPU and
// HLE code reaches guest memory with a plain cast (Ptr::get). The allocator
// never hands out guest pages outside the window.
//
// Backing is committed in 1 MiB granules on first allocation and kept for the
// process: a freed range keeps its pages (zeroed again when reallocated), so
// guest memory costs at most its high-water mark.
//
// The backing pages come from the alias region (0xC0000000-0xFFFFFFFF, as large
// as the window): physical memory mapped there with svcMapPhysicalMemory, at
// guest + 0x40000000. That leaves the whole 1 GiB heap to Vita3K and Mesa.
// The loader grants the system resource this call needs only to 64-bit
// programs; the patched kernel lets a Vita-layout process map without one.
// With an older patched kernel the call fails and the heap backs guest memory.
static constexpr uint64_t IDENTITY_BASE = 0x80000000ULL;
static constexpr uint64_t IDENTITY_END = 0xC0000000ULL;
static constexpr uint64_t IDENTITY_GRANULE = 0x100000ULL;
static constexpr uint32_t IDENTITY_GRANULES = static_cast<uint32_t>((IDENTITY_END - IDENTITY_BASE) / IDENTITY_GRANULE);

struct IdentityRun {
    uint64_t guest;
    void *backing;
    uint64_t size;
    bool physical; // backing mapped in the alias region, not heap
};

static std::mutex g_identity_mutex;
static std::vector<bool> g_identity_backed(IDENTITY_GRANULES, false);
static std::vector<IdentityRun> g_identity_runs;
static bool g_identity_ready = false;
static uint64_t g_identity_committed = 0;
// Alias-region address minus guest address for physical backing; 0 = heap.
static uint64_t g_identity_alias_offset = 0;

// svcMapPhysicalMemory / svcUnmapPhysicalMemory with the AArch32 argument
// layout (r0 = address, r1 = size); libnx32 does not provide them.
static Result identity_map_physical(uint64_t address, uint64_t size, bool map) {
    register uint32_t r0 __asm__("r0") = static_cast<uint32_t>(address);
    register uint32_t r1 __asm__("r1") = static_cast<uint32_t>(size);
    if (map)
        __asm__ volatile("svc 0x2C" : "+r"(r0), "+r"(r1) : : "r2", "r3", "r12", "memory");
    else
        __asm__ volatile("svc 0x2D" : "+r"(r0), "+r"(r1) : : "r2", "r3", "r12", "memory");
    return r0;
}

static void identity_release_backing(const IdentityRun &run) {
    if (run.physical)
        identity_map_physical(reinterpret_cast<uintptr_t>(run.backing), run.size, false);
    else
        ::free(run.backing);
}
static bool g_switch_commit_failed = false;
// No page table in this mode; kept for the shared page-table code.
static constexpr PagePtr SWITCH_UNBACKED_PAGE = nullptr;
// deinit_mem's per-game cleanup: there is nothing to undo between games.
static constexpr bool g_switch_pool_ready = false;
static bool g_switch_pool_cleanup_failed = false;

static bool identity_in_window(uint64_t start, uint64_t size) {
    return start >= IDENTITY_BASE && size <= IDENTITY_END - start;
}

// Back [start, start+size) (inside the window), one svcMapProcessCodeMemory per
// run of missing granules. Each run's heap pages belong to the mapping from
// then on.
static bool identity_commit(uint64_t start, uint64_t size, const char *name) {
    const std::lock_guard<std::mutex> lock(g_identity_mutex);
    const uint32_t first = static_cast<uint32_t>((start - IDENTITY_BASE) / IDENTITY_GRANULE);
    const uint32_t last = static_cast<uint32_t>((start + size - 1 - IDENTITY_BASE) / IDENTITY_GRANULE);
    const Handle self = envAcquireOwnProcessHandle();
    for (uint32_t g = first; g <= last;) {
        if (g_identity_backed[g]) {
            g++;
            continue;
        }
        uint32_t count = 1;
        while (g + count <= last && !g_identity_backed[g + count])
            count++;
        const uint64_t guest = IDENTITY_BASE + static_cast<uint64_t>(g) * IDENTITY_GRANULE;
        const uint64_t run_size = static_cast<uint64_t>(count) * IDENTITY_GRANULE;
        void *backing = nullptr;
        bool physical = false;
        if (g_identity_alias_offset) {
            const uint64_t alias = guest + g_identity_alias_offset;
            const Result prc = identity_map_physical(alias, run_size, true);
            if (R_SUCCEEDED(prc)) {
                backing = reinterpret_cast<void *>(static_cast<uintptr_t>(alias));
                physical = true;
            } else {
                LOG_WARN("Guest memory: this kernel does not map physical memory for the process (0x{:X}); "
                         "guest memory comes from the heap (update the patched package3)",
                    prc);
                g_identity_alias_offset = 0;
            }
        }
        if (!backing)
            backing = memalign(0x1000, static_cast<size_t>(run_size));
        if (!backing) {
            LOG_CRITICAL("Guest memory: no heap left to back {} MiB at 0x{:X} for '{}'", run_size >> 20, guest, name);
            return false;
        }
        // The pages keep their contents through the move (the data cache is
        // physically tagged); the allocation zeroes what it uses.
        Result rc = svcMapProcessCodeMemory(self, guest, reinterpret_cast<uintptr_t>(backing), run_size);
        if (R_SUCCEEDED(rc)) {
            rc = svcSetProcessMemoryPermission(self, guest, run_size, Perm_Rw);
            if (R_FAILED(rc))
                svcUnmapProcessCodeMemory(self, guest, reinterpret_cast<uintptr_t>(backing), run_size);
        }
        const IdentityRun run = { guest, backing, run_size, physical };
        if (R_FAILED(rc)) {
            identity_release_backing(run);
            LOG_CRITICAL("Guest memory: could not map {} MiB at 0x{:X} for '{}' (rc=0x{:X}, process handle 0x{:X})",
                run_size >> 20, guest, name, rc, self);
            return false;
        }
        g_identity_runs.push_back(run);
        for (uint32_t i = 0; i < count; i++)
            g_identity_backed[g + i] = true;
        g += count;
        g_identity_committed += run_size;
        // The heap (1 GiB) holds Vita3K and Mesa's buffers, and guest memory
        // too when it is not physical memory of its own.
        const struct mallinfo heap = mallinfo();
        LOG_INFO("Guest memory: +{} MiB at 0x{:X} for '{}' ({}); guest total {} MiB, heap in use {} MiB of {} MiB",
            run_size >> 20, guest, name, physical ? "own memory" : "from the heap", g_identity_committed >> 20,
            static_cast<uint32_t>(heap.uordblks) >> 20, static_cast<uint32_t>(heap.arena) >> 20);
    }
    return true;
}

// Nothing to release per allocation: freed guest pages keep their backing.
static bool switch_decommit_range(MemState &, uint64_t, uint64_t) {
    return true;
}

Address switch_host_to_guest(const MemState &, const void *host) {
    const uint64_t address = reinterpret_cast<uintptr_t>(host);
    return identity_in_window(address, 1) ? static_cast<Address>(address) : 0;
}

// Checks that the patched kernel gave this process the Vita layout: the whole
// window must be unmapped address space.
bool switch_reserve_guest_region() {
    if (g_identity_ready)
        return true;
    MemoryInfo info = {};
    u32 page_info = 0;
    const Result rc = svcQueryMemory(&info, &page_info, IDENTITY_BASE);
    u64 heap = 0, alias = 0;
    svcGetInfo(&heap, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0);
    if (R_FAILED(rc) || (info.type & 0xFF) != MemType_Unmapped || info.addr > IDENTITY_BASE
        || info.addr + info.size < IDENTITY_END) {
        LOG_CRITICAL("Guest memory: 0x{:X}-0x{:X} is not free (heap region at 0x{:X}, alias region at 0x{:X}). "
                     "Games need the Atmosphère 'Vita layout' kernel patch (see the README).",
            IDENTITY_BASE, IDENTITY_END, heap, alias);
        return false;
    }
    g_identity_ready = true;
    // Physical backing at guest + offset needs the whole alias region free and
    // at least as large as the window.
    u64 alias_size = 0;
    svcGetInfo(&alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0);
    MemoryInfo alias_info = {};
    if (alias >= IDENTITY_END && alias_size >= IDENTITY_END - IDENTITY_BASE
        && R_SUCCEEDED(svcQueryMemory(&alias_info, &page_info, alias)) && (alias_info.type & 0xFF) == MemType_Unmapped
        && alias_info.addr <= alias && alias_info.addr + alias_info.size >= alias + (IDENTITY_END - IDENTITY_BASE))
        g_identity_alias_offset = alias - IDENTITY_BASE;
    LOG_INFO("Guest memory: identity window 0x{:X}-0x{:X} (heap region at 0x{:X}, alias region at 0x{:X}, +{} MiB); "
             "backing {}",
        IDENTITY_BASE, IDENTITY_END, heap, alias, alias_size >> 20,
        g_identity_alias_offset ? "physical memory in the alias region" : "the heap");
    return true;
}

bool switch_release_page_table_region() {
    const std::lock_guard<std::mutex> lock(g_identity_mutex);
    const Handle self = envAcquireOwnProcessHandle();
    bool released = true;
    std::vector<IdentityRun> kept;
    for (const IdentityRun &run : g_identity_runs) {
        const Result rc = svcUnmapProcessCodeMemory(self, run.guest, reinterpret_cast<uintptr_t>(run.backing), run.size);
        if (R_FAILED(rc)) {
            LOG_ERROR("Guest memory: could not unmap 0x{:X} (+0x{:X}): 0x{:X}", run.guest, run.size, rc);
            kept.push_back(run);
            released = false;
            continue;
        }
        identity_release_backing(run);
        const uint32_t first = static_cast<uint32_t>((run.guest - IDENTITY_BASE) / IDENTITY_GRANULE);
        for (uint64_t i = 0; i < run.size / IDENTITY_GRANULE; i++)
            g_identity_backed[first + i] = false;
    }
    g_identity_runs = std::move(kept);
    return released;
}

void switch_release_guest_region() {
    if (!switch_release_page_table_region())
        LOG_ERROR("Guest memory: some of the window is still mapped");
}

// Making code executable. Mesosphère turns a code mapping that is made
// writable into "code data" for good (SetProcessMemoryPermission), and only
// "code" can become executable; every guest page is writable once committed.
// So loaded code pages are unmapped (their heap backing becomes ordinary
// writable memory again, contents intact), mapped afresh and made
// read-execute. A later write into executable code (write_guest_code) goes
// through a second mapping and never unmaps the code.
//
// For each part of [start, end) (page-aligned) inside one backing run: the
// guest address, its backing and its size. Caller holds g_identity_mutex.
template <typename F>
static bool identity_for_each_backing(uint64_t start, uint64_t end, F &&fn) {
    for (uint64_t at = start; at < end;) {
        const IdentityRun *run = nullptr;
        for (const IdentityRun &r : g_identity_runs) {
            if (at >= r.guest && at < r.guest + r.size) {
                run = &r;
                break;
            }
        }
        if (!run) {
            LOG_ERROR("Guest memory: 0x{:X} has no backing", at);
            return false;
        }
        const uint64_t part_end = std::min(end, run->guest + run->size);
        const uintptr_t backing = reinterpret_cast<uintptr_t>(run->backing) + static_cast<uintptr_t>(at - run->guest);
        if (!fn(at, backing, part_end - at))
            return false;
        at = part_end;
    }
    return true;
}

static bool identity_unmap(uint64_t guest, uintptr_t backing, uint64_t size) {
    const Result rc = svcUnmapProcessCodeMemory(envAcquireOwnProcessHandle(), guest, backing, size);
    if (R_FAILED(rc))
        LOG_ERROR("Guest memory: could not unmap 0x{:X} (+0x{:X}) to rewrite it (0x{:X})", guest, size, rc);
    return R_SUCCEEDED(rc);
}

static bool identity_map_executable(uint64_t guest, uintptr_t backing, uint64_t size) {
    const Handle self = envAcquireOwnProcessHandle();
    Result rc = svcMapProcessCodeMemory(self, guest, backing, size);
    if (R_SUCCEEDED(rc))
        rc = svcSetProcessMemoryPermission(self, guest, size, Perm_Rx); // also makes the caches coherent
    if (R_FAILED(rc))
        LOG_ERROR("Guest memory: could not map 0x{:X} (+0x{:X}) as code (0x{:X})", guest, size, rc);
    return R_SUCCEEDED(rc);
}

// A new allocation over pages that held code (a module unloaded since): they
// are still read-execute, so they are made writable again before the
// allocation zeroes them. set_guest_code_executable remaps them as code if
// code is loaded there again.
static bool identity_make_writable(uint64_t start, uint64_t end) {
    const std::lock_guard<std::mutex> lock(g_identity_mutex);
    const Handle self = envAcquireOwnProcessHandle();
    bool ok = true;
    for (uint64_t at = start; at < end;) {
        MemoryInfo info = {};
        u32 page_info = 0;
        if (R_FAILED(svcQueryMemory(&info, &page_info, at)) || !info.size)
            return false;
        const uint64_t block_end = std::min<uint64_t>(end, static_cast<uint64_t>(info.addr) + info.size);
        if (info.perm & Perm_X) {
            const Result rc = svcSetProcessMemoryPermission(self, at, block_end - at, Perm_Rw);
            if (R_FAILED(rc)) {
                LOG_ERROR("Guest memory: could not make former code at 0x{:X} (+0x{:X}) writable (0x{:X})", at, block_end - at, rc);
                ok = false;
            }
        }
        at = block_end;
    }
    return ok;
}

bool set_guest_code_executable(const MemState &, Address addr, uint32_t size) {
    const uint64_t start = addr & ~0xFFFull;
    const uint64_t end = (static_cast<uint64_t>(addr) + size + 0xFFF) & ~0xFFFull;
    if (!size || !identity_in_window(start, end - start))
        return false;
    const std::lock_guard<std::mutex> lock(g_identity_mutex);
    return identity_for_each_backing(start, end, [](uint64_t guest, uintptr_t backing, uint64_t part) {
        const uint64_t part_end = guest + part;
        for (uint64_t at = guest; at < part_end;) {
            MemoryInfo info = {};
            u32 page_info = 0;
            if (R_FAILED(svcQueryMemory(&info, &page_info, at)) || !info.size)
                return false;
            const uint64_t seg_end = std::min<uint64_t>(part_end, static_cast<uint64_t>(info.addr) + info.size);
            const uint64_t seg_size = seg_end - at;
            const uintptr_t seg_backing = backing + static_cast<uintptr_t>(at - guest);
            if (info.perm == Perm_Rx) {
                armICacheInvalidate(reinterpret_cast<void *>(static_cast<uintptr_t>(at)), static_cast<size_t>(seg_size));
            } else if (!identity_unmap(at, seg_backing, seg_size) || !identity_map_executable(at, seg_backing, seg_size)) {
                return false;
            }
            at = seg_end;
        }
        return true;
    });
}

// Writes into code that may be running on another thread at the same time:
// an executable page stays mapped and executable throughout. Its physical
// pages are mapped a second time at a free address, writable (svcMapProcess-
// Memory, as the startup relocator patches the program's own code), written
// there and unmapped; then the caches are made coherent.
static bool identity_write_executable_page(uint64_t page, const uint8_t *data, uint64_t offset, uint64_t length) {
    const Handle self = envAcquireOwnProcessHandle();
    virtmemLock();
    void *const alias = virtmemFindCodeMemory(0x1000, 0x1000);
    Result rc = alias ? svcMapProcessMemory(alias, self, page, 0x1000) : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    virtmemUnlock();
    if (R_FAILED(rc)) {
        LOG_ERROR("Guest memory: could not map code page 0x{:X} to write it (0x{:X})", page, rc);
        return false;
    }
    std::memcpy(static_cast<uint8_t *>(alias) + offset, data, static_cast<size_t>(length));
    rc = svcUnmapProcessMemory(alias, self, page, 0x1000);
    if (R_FAILED(rc))
        LOG_ERROR("Guest memory: could not unmap the alias of code page 0x{:X} (0x{:X})", page, rc);
    // Cleans the bytes to the point of unification and invalidates every
    // core's instruction cache (libnx32's cache32.c).
    armICacheInvalidate(reinterpret_cast<void *>(static_cast<uintptr_t>(page + offset)), static_cast<size_t>(length));
    return R_SUCCEEDED(rc);
}

bool write_guest_code(const MemState &, Address addr, const void *data, uint32_t size) {
    if (!size)
        return true;
    if (!identity_in_window(addr, size))
        return false;
    const std::lock_guard<std::mutex> lock(g_identity_mutex);
    const uint64_t first_page = addr & ~0xFFFull;
    const uint64_t end = static_cast<uint64_t>(addr) + size;
    const uint64_t last_page = (end - 1) & ~0xFFFull;
    const uintptr_t src_addr = reinterpret_cast<uintptr_t>(data);
    const bool backward = src_addr < addr && src_addr + size > addr;
    bool ok = true;
    const auto write_page = [&](uint64_t page) {
        const uint64_t lo = std::max<uint64_t>(page, addr);
        const uint64_t hi = std::min<uint64_t>(page + 0x1000, end);
        const uint8_t *const bytes = static_cast<const uint8_t *>(data) + (lo - addr);
        MemoryInfo info = {};
        u32 page_info = 0;
        if (R_SUCCEEDED(svcQueryMemory(&info, &page_info, page)) && (info.perm & Perm_X))
            ok &= identity_write_executable_page(page, bytes, lo - page, hi - lo);
        else
            std::memmove(reinterpret_cast<void *>(static_cast<uintptr_t>(lo)), bytes, static_cast<size_t>(hi - lo));
    };
    if (backward) {
        for (uint64_t page = last_page;; page -= 0x1000) {
            write_page(page);
            if (page == first_page)
                break;
        }
    } else {
        for (uint64_t page = first_page; page <= last_page; page += 0x1000)
            write_page(page);
    }
    return ok;
}

// Write tracking. The texture cache write-protects large textures once they
// are uploaded (add_protect, MemPerm::ReadOnly) instead of hashing them every
// scene. A CPU write to such a page faults; the exception handler
// (native_cpu.cpp) calls identity_handle_write_fault, which marks the texture
// dirty and makes its pages writable again (handle_access_violation), and the
// write is retried. Committed guest data is "alias code data" (type 0x09),
// which svcSetMemoryPermission switches between R and RW;
// svcSetProcessMemoryPermission refuses it (no FlagCode). Code pages (RX) are
// never changed. A write the kernel does for Vita3K (a file read or socket
// receive into guest memory) does not fault on a read-only page but fails, so
// those callers make the range writable first (prepare_guest_write).
static MemState *g_identity_state = nullptr;
static constexpr u32 IDENTITY_DATA_TYPE = MemType_ModuleCodeMutable;

static void identity_set_data_permission(uint64_t start, uint64_t end, u32 perm) {
    for (uint64_t at = start; at < end;) {
        MemoryInfo info = {};
        u32 page_info = 0;
        if (R_FAILED(svcQueryMemory(&info, &page_info, at)) || !info.size)
            return;
        const uint64_t block_end = std::min<uint64_t>(end, info.addr + info.size);
        if ((info.type & 0xFF) == IDENTITY_DATA_TYPE && !(info.perm & Perm_X) && info.perm != perm) {
            const Result rc = svcSetMemoryPermission(reinterpret_cast<void *>(static_cast<uintptr_t>(at)),
                static_cast<size_t>(block_end - at), perm);
            if (R_FAILED(rc))
                LOG_ERROR("Guest memory: could not make 0x{:X} (+0x{:X}) {} (0x{:X})", at, block_end - at,
                    perm == Perm_R ? "read-only" : "writable", rc);
        }
        at = block_end;
    }
}

static void identity_protect(Address addr, uint32_t size, MemPerm perm) {
    const uint64_t start = addr & ~0xFFFull;
    const uint64_t end = (static_cast<uint64_t>(addr) + size + 0xFFF) & ~0xFFFull;
    if (!size || !identity_in_window(start, end - start))
        return;
    identity_set_data_permission(start, end, perm == MemPerm::ReadOnly ? Perm_R : Perm_Rw);
}

// The exception handlers take g_identity_mutex too. A fault on a thread that
// already holds it would wait for itself, so they give up after 100 ms (and
// the fault is reported as one) rather than hang.
static std::unique_lock<std::mutex> identity_lock_from_handler() {
    std::unique_lock<std::mutex> lock(g_identity_mutex, std::try_to_lock);
    for (int i = 0; !lock.owns_lock() && i < 2000; i++) {
        svcSleepThread(50'000);
        (void)lock.try_lock();
    }
    return lock;
}

// Code written while the program runs: a taiHEN hook or plugin, a homebrew
// loader's patches (kubridge), a JIT. A write into guest code makes its page
// writable data, no longer executable; when code on it runs again
// (identity_handle_exec_fault) it becomes code once more. Vita3K's own
// patches go through write_guest_code, which leaves running code executable.
static bool identity_code_page_writable(uint64_t page) {
    const auto lock = identity_lock_from_handler();
    if (!lock.owns_lock())
        return false;
    MemoryInfo info = {};
    u32 page_info = 0;
    if (R_FAILED(svcQueryMemory(&info, &page_info, page)))
        return false;
    if (!(info.perm & Perm_X))
        return (info.perm & Perm_W) != 0; // another thread's fault got here first
    return R_SUCCEEDED(svcSetProcessMemoryPermission(envAcquireOwnProcessHandle(), page, 0x1000, Perm_Rw));
}

bool identity_handle_exec_fault(uint32_t address) {
    MemState *const state = g_identity_state;
    if (!state || !identity_in_window(address, 1))
        return false;
    const uint64_t page = address & ~0xFFFull;
    MemoryInfo info = {};
    u32 page_info = 0;
    if (R_FAILED(svcQueryMemory(&info, &page_info, page)))
        return false;
    if (info.perm & Perm_X)
        return true;
    if ((info.type & 0xFF) != IDENTITY_DATA_TYPE || !(info.perm & Perm_R))
        return false;
    // A page the texture cache watches: it hears of the change first.
    if (!(info.perm & Perm_W))
        handle_access_violation(*state, reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(page)), true);
    const auto lock = identity_lock_from_handler();
    if (!lock.owns_lock())
        return false;
    if (R_SUCCEEDED(svcQueryMemory(&info, &page_info, page)) && (info.perm & Perm_X))
        return true;
    return identity_for_each_backing(page, page + 0x1000, [](uint64_t guest, uintptr_t backing, uint64_t part) {
        return identity_unmap(guest, backing, part) && identity_map_executable(guest, backing, part);
    });
}

bool identity_handle_unmapped_fault(uint32_t address) {
    if (!g_identity_state || !identity_in_window(address, 1))
        return false;
    // A page that is being made code is briefly unmapped: wait for that to end.
    if (!identity_lock_from_handler().owns_lock())
        return false;
    MemoryInfo info = {};
    u32 page_info = 0;
    return R_SUCCEEDED(svcQueryMemory(&info, &page_info, address)) && (info.type & 0xFF) != MemType_Unmapped
        && info.perm != Perm_None;
}

bool identity_handle_write_fault(uint32_t address) {
    MemState *const state = g_identity_state;
    if (!state || !identity_in_window(address, 1))
        return false;
    MemoryInfo info = {};
    u32 page_info = 0;
    if (R_FAILED(svcQueryMemory(&info, &page_info, address)))
        return false;
    if (info.perm & Perm_X)
        return identity_code_page_writable(address & ~0xFFFull);
    if ((info.type & 0xFF) != IDENTITY_DATA_TYPE)
        return false;
    // Another thread's fault made it writable in the meantime: just retry.
    if (info.perm & Perm_W)
        return true;
    if (!handle_access_violation(*state, reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(address)), true)) {
        // Not allocated guest memory: before write tracking such a write went
        // through, so it still does.
        const uint64_t page = address & ~0xFFFull;
        identity_set_data_permission(page, page + 0x1000, Perm_Rw);
    }
    return true;
}
#else
// The reservation backing state.memory (needed to release the address space).
static VirtmemReservation *g_switch_mem_reservation = nullptr;
// Guest reservation base in the Stack region (reserved early, before threads and
// the renderer fragment that region).
static void *g_switch_base = nullptr;
// Size of the physically-backed host region reserved in the Stack region (the
// largest contiguous slice). The guest address space is the full TOTAL_MEM_SIZE;
// guest pages are mapped onto this smaller host region via the page table.
static size_t g_switch_host_size = 0;
// Set when a guest page cannot be committed, so init() aborts cleanly instead of
// faulting on the following memset.
static bool g_switch_commit_failed = false;

// Physically-backed pool (heap memory) whose pages are aliased into the guest
// reservation with svcMapMemory. Tracks which pool page backs each guest page so
// frees can unmap and recycle it.
static uint8_t *g_switch_pool = nullptr;
// Free host-page runs as {start_slot -> page_count}, kept coalesced. Each guest
// allocation is backed by a CONTIGUOUS run of host pages: guest code and the
// module loader do bulk memcpy/memset across a whole guest allocation, which only
// lands correctly when the underlying host pages are contiguous. A LIFO free-list
// fragments after frees (e.g. resolved var-import stubs) and silently corrupts
// those bulk operations, so a run allocator is mandatory, not an optimisation.
static std::map<uint32_t, uint32_t> g_switch_pool_runs;
static size_t g_switch_pool_free_pages = 0;
static std::vector<int32_t> g_switch_guest_pool; // guest page -> pool page (-1 = unmapped)
static std::vector<int32_t> g_switch_pool_guest; // pool page -> guest page (-1 = free); reverse map for host->guest (Ptr(host, mem))
static std::mutex g_switch_pool_mutex;
static bool g_switch_pool_ready = false;
// If a per-session alias cannot be removed, a new title must not reuse the
// surviving mapping with a fresh allocator/page table.
static bool g_switch_pool_cleanup_failed = false;

#ifdef __SWITCH2__
// The host page behind guest page 0 while init() keeps it inaccessible. It is a pool page,
// which keeps that permission until it is given back (see switch_restore_null_page).
static void *g_switch_null_host = nullptr;

static void switch_restore_null_page() {
    if (g_switch_null_host) {
        svcSetMemoryPermission(g_switch_null_host, 0x1000, Perm_Rw);
        g_switch_null_host = nullptr;
    }
}
#endif

// Entry for a guest page with no host backing. Must be null: Dynarmic only diverts
// to the checked memory callbacks on a zero entry, and the desktop "identity" entry
// (memory.get() + addr, which faults inside its 4 GiB PROT_NONE reservation) lands
// outside the far smaller Switch pool for any high guest address.
static constexpr PagePtr SWITCH_UNBACKED_PAGE = nullptr;

static bool switch_pool_init(size_t pool_bytes, uint32_t total_pages) {
    if (g_switch_pool_ready)
        return true;
    g_switch_pool = static_cast<uint8_t *>(memalign(0x1000, pool_bytes));
    if (!g_switch_pool) {
        LOG_CRITICAL("Failed to allocate {} byte guest memory pool", pool_bytes);
        return false;
    }
    const uint32_t pool_pages = static_cast<uint32_t>(pool_bytes / 0x1000);
    try {
        g_switch_pool_runs.clear();
        g_switch_pool_runs[0] = pool_pages; // one big free run
        g_switch_pool_free_pages = pool_pages;
        g_switch_guest_pool.assign(total_pages, -1);
        g_switch_pool_guest.assign(pool_pages, -1);
    } catch (const std::bad_alloc &) {
        LOG_CRITICAL("Failed to allocate guest memory pool metadata ({} guest pages, {} pool pages)",
            total_pages, pool_pages);
        g_switch_pool_runs.clear();
        g_switch_pool_free_pages = 0;
        g_switch_guest_pool.clear();
        g_switch_pool_guest.clear();
        free(g_switch_pool);
        g_switch_pool = nullptr;
        return false;
    }
    g_switch_pool_ready = true;
    g_switch_pool_cleanup_failed = false;
    LOG_INFO("Guest memory pool: {} bytes ({} pages) at {}", pool_bytes, pool_pages, fmt::ptr(g_switch_pool));
    return true;
}

// Allocate a contiguous run of n free pool pages (first-fit). Returns the start
// slot, or UINT32_MAX if no single run is large enough. Caller holds the pool mutex.
static uint32_t switch_pool_alloc_run(uint32_t n) {
    for (auto it = g_switch_pool_runs.begin(); it != g_switch_pool_runs.end(); ++it) {
        if (it->second >= n) {
            const uint32_t start = it->first;
            const uint32_t remain = it->second - n;
            g_switch_pool_runs.erase(it);
            if (remain > 0)
                g_switch_pool_runs[start + n] = remain;
            g_switch_pool_free_pages -= n;
            return start;
        }
    }
    return UINT32_MAX;
}

// Return run [start, start+n) to the free set, coalescing with adjacent runs.
static void switch_pool_free_run(uint32_t start, uint32_t n) {
    // Coalescing grows `n` into the combined run; only the caller's pages become free.
    const uint32_t newly_freed = n;
    auto it = g_switch_pool_runs.lower_bound(start);
    if (it != g_switch_pool_runs.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second == start) { // predecessor ends at start
            start = prev->first;
            n += prev->second;
            g_switch_pool_runs.erase(prev);
        }
    }
    auto succ = g_switch_pool_runs.find(start + n); // successor begins at end
    if (succ != g_switch_pool_runs.end()) {
        n += succ->second;
        g_switch_pool_runs.erase(succ);
    }
    g_switch_pool_runs[start] = n;
    g_switch_pool_free_pages += newly_freed;
}

// Permanently remove a single pool slot from the free set (splitting its run). Used
// when a stray kernel mapping (a thread's TLS/stack) has taken that slot's
// destination inside our reservation — the Switch kernel does not honour
// virtmemAddReservation — so it can never be committed and the allocator must route
// around it. Caller holds the pool mutex.
static void switch_pool_block_slot(uint32_t pp) {
    auto it = g_switch_pool_runs.upper_bound(pp); // first run starting after pp
    if (it == g_switch_pool_runs.begin())
        return; // nothing starts at/before pp -> not currently free
    --it;
    const uint32_t start = it->first;
    const uint32_t count = it->second;
    if (pp < start || pp >= start + count)
        return; // pp is not in a free run (already allocated or blocked)
    g_switch_pool_runs.erase(it);
    if (pp > start)
        g_switch_pool_runs[start] = pp - start; // left remainder
    if (pp + 1 < start + count)
        g_switch_pool_runs[pp + 1] = (start + count) - (pp + 1); // right remainder
    g_switch_pool_free_pages -= 1;
}

// Unmap each pool-backed guest page in [start, start+size) and recycle its pool
// page. Mirrors the mprotect(PROT_NONE)/svcUnmapPhysicalMemory decommit path.
static bool switch_decommit_range(MemState &state, uint64_t start, uint64_t size) {
    std::lock_guard<std::mutex> lock(g_switch_pool_mutex);
    const uint32_t gp0 = static_cast<uint32_t>(start / 0x1000);
    const uint32_t npages = static_cast<uint32_t>(size / 0x1000);
    bool all_unmapped = true;
    uint32_t i = 0;
    while (i < npages) {
        const int32_t pp = g_switch_guest_pool[gp0 + i];
        if (pp < 0) {
            i++;
            continue;
        }
        // Extend a maximal run of consecutive guest pages backed by consecutive pool
        // slots, so it unmaps in one svcUnmapMemory (mirrors the batched map above and
        // keeps the kernel memory-block count low).
        uint32_t runlen = 1;
        while (i + runlen < npages && g_switch_guest_pool[gp0 + i + runlen] == pp + static_cast<int32_t>(runlen))
            runlen++;
#ifdef __SWITCH2__
        const Result rc = 0; // (the guest page is the pool page itself)
#else
        uint8_t *const host = state.memory.get() + static_cast<size_t>(pp) * 0x1000;
        void *const src = g_switch_pool + static_cast<size_t>(pp) * 0x1000;
        const Result rc = svcUnmapMemory(host, src, static_cast<size_t>(runlen) * 0x1000);
#endif
        if (R_FAILED(rc)) {
            // The kernel alias is still live. Keep both maps and keep the pool
            // run allocated; recycling it would give two guest ranges the same
            // physical backing and corrupt both.
            LOG_CRITICAL("svcUnmapMemory failed: 0x{:X}; retaining {} pool page(s)", rc, runlen);
            all_unmapped = false;
            i += runlen;
            continue;
        }
        for (uint32_t k = 0; k < runlen; k++) {
            if (state.use_page_table)
                state.page_table[gp0 + i + k] = SWITCH_UNBACKED_PAGE;
            g_switch_guest_pool[gp0 + i + k] = -1;
            g_switch_pool_guest[pp + k] = -1;
        }
        switch_pool_free_run(static_cast<uint32_t>(pp), runlen); // coalesces into runs
        i += runlen;
    }
    return all_unmapped;
}

// Reverse of the page table: convert a HOST pointer (into state.memory, which is
// laid out by POOL SLOT) back to its guest address. The naive `host - memory`
// used by Ptr(T*, mem) is correct only for the linear desktop mapping; on Switch
// the guest->host mapping is non-linear (guest page -> arbitrary pool slot), so it
// returned the pool-slot offset instead of the guest address (e.g. guest
// 0x88126130 whose page mapped to pool slot 0x08126 came back as 0x08126130 --
// looking like a "bit-31 clear"). Any HLE code that builds a Ptr from a host
// pointer (sceClibMspaceCreate, ...) needs this. Returns 0 if the host pointer is
// not inside a mapped pool slot.
Address switch_host_to_guest(const MemState &state, const void *host) {
    const uint8_t *const base = state.memory.get();
    const uint8_t *const h = static_cast<const uint8_t *>(host);
    if (!h || h < base)
        return 0;
    const size_t byte_off = static_cast<size_t>(h - base);
    const uint32_t pp = static_cast<uint32_t>(byte_off / 0x1000);
    const uint32_t in_page = static_cast<uint32_t>(byte_off % 0x1000);
    if (pp >= g_switch_pool_guest.size() || g_switch_pool_guest[pp] < 0)
        return 0;
    return static_cast<uint32_t>(g_switch_pool_guest[pp]) * 0x1000u + in_page;
}
#endif // VITA3K_IDENTITY_MEMORY
#else
#include <csignal>
#include <sys/mman.h>
#include <unistd.h>
#endif

// Full 32-bit Vita guest address space. On Switch this is the address range the
// allocator and page table cover; the physical/host backing is smaller (only the
// contiguous slice we can reserve in the Stack region) and mapped in via the page
// table, which lets high guest pages (e.g. the eboot at 0x81000000) live on low
// host pages.
constexpr uint64_t TOTAL_MEM_SIZE = GiB(4);
constexpr bool LOG_PROTECT = false;
#ifdef NDEBUG
constexpr bool PAGE_NAME_TRACKING = false;
#else
constexpr bool PAGE_NAME_TRACKING = true;
#endif

// TODO: support multiple handlers
static AccessViolationHandler access_violation_handler;
static void register_access_violation_handler(const AccessViolationHandler &handler);

static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, const char *name);
static void delete_memory(uint8_t *memory);

#ifdef _WIN32
static std::string get_error_msg() {
    return std::system_category().message(GetLastError());
}
#else
static std::string get_error_msg() {
    return strerror(errno);
}
#endif

#if defined(__SWITCH__) && !defined(VITA3K_IDENTITY_MEMORY)
bool switch_reserve_guest_region() {
    if (g_switch_base) {
        if (g_switch_pool_cleanup_failed) {
            LOG_CRITICAL("Guest page-table pool still has aliases from the previous session");
            return false;
        }
        return true;
    }
    constexpr u64 ALIGN = 0x200000; // 2 MiB
#ifdef __SWITCH2__
    u64 want = TOTAL_MEM_SIZE;
#else
    u64 stack_a = 0, stack_s = 0;
    svcGetInfo(&stack_a, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&stack_s, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);

    // The Stack region (the only valid svcMapMemory destination) is split by the
    // main thread stack. Scan it for the largest free contiguous chunk (a random
    // virtmemFindStack under-reports it), and reserve that.
    const u64 region_end = stack_a + stack_s;
    std::vector<std::pair<u64, u64>> free_chunks; // begin, end
    u64 best_addr = 0, best_size = 0, addr = stack_a;
    while (addr < region_end) {
        MemoryInfo mi = {};
        u32 pi = 0;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr)))
            break;
        u64 blk_end = mi.addr + mi.size;
        if (blk_end > region_end)
            blk_end = region_end;
        if ((mi.type & 0xFF) == MemType_Unmapped) {
            const u64 fs = mi.addr < stack_a ? stack_a : mi.addr;
            if (blk_end > fs)
                free_chunks.emplace_back(fs, blk_end);
            if (blk_end > fs && blk_end - fs > best_size) {
                best_size = blk_end - fs;
                best_addr = fs;
            }
        }
        if (blk_end <= addr)
            break;
        addr = blk_end;
    }

    u64 base = (best_addr + ALIGN - 1) & ~(ALIGN - 1);
    u64 avail = (base < best_addr + best_size) ? (best_addr + best_size - base) : 0;
    avail &= ~(ALIGN - 1);
    u64 want = avail < TOTAL_MEM_SIZE ? avail : TOTAL_MEM_SIZE;
#endif

    // The full Vita address space remains reserved virtually, but eagerly backing
    // every byte would waste unified RAM and starve NVK. Scale physical backing
    // from Horizon's actual memory class, while preserving a stock-console-safe
    // amount of ordinary newlib heap after the pool allocation.
    u64 total_memory = 0, heap_base = 0;
    svcGetInfo(&total_memory, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&heap_base, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    const u64 heap_end = reinterpret_cast<u64>(fake_heap_end);
    const u64 committed_heap = heap_end > heap_base ? heap_end - heap_base : 0;
    constexpr u64 MIN_POOL = 0x20000000; // 512 MiB hard minimum
    constexpr u64 PREFERRED_POOL_MIN = 0x30000000; // 768 MiB on stock memory
    constexpr u64 PREFERRED_POOL_MAX = 0x50000000; // 1.25 GiB on RAM mods
    constexpr u64 HOST_HEAP_RESERVE = 0x40000000; // 1 GiB after guest backing
    const u64 scaled_pool = total_memory / 6;
    const u64 preferred_pool = std::clamp(scaled_pool, PREFERRED_POOL_MIN, PREFERRED_POOL_MAX) & ~(ALIGN - 1);
    want = std::min(want, preferred_pool);
    if (committed_heap > HOST_HEAP_RESERVE + MIN_POOL)
        want = std::min(want, (committed_heap - HOST_HEAP_RESERVE) & ~(ALIGN - 1));

    LOG_INFO("Guest backing plan: total={} MiB, committed host heap={} MiB, preferred pool={} MiB, selected={} MiB, host reserve={} MiB",
        total_memory >> 20, committed_heap >> 20, preferred_pool >> 20, want >> 20, HOST_HEAP_RESERVE >> 20);

#ifdef __SWITCH2__
    if (want < MIN_POOL) {
        LOG_CRITICAL("Too little memory for the guest pool: 0x{:X} bytes", want);
        return false;
    }
    if (!switch_pool_init(want, static_cast<uint32_t>(TOTAL_MEM_SIZE / STANDARD_PAGE_SIZE)))
        return false;
    g_switch_base = g_switch_pool;
    g_switch_host_size = want;
    return true;
#else
    // The address Horizon gave this program can leave no chunk of that size: take several of them, and
    // never hand out the slots in between.
    const bool spans_chunks = want < MIN_POOL;
    if (spans_chunks) {
        constexpr u64 MAX_GAPS = 0x10000000; // lost backing
        u64 best_free = 0;
        u64 best_longest = 0; // a game can allocate most of its memory at once
        for (size_t first = 0; first < free_chunks.size(); first++) {
            const u64 begin = (free_chunks[first].first + ALIGN - 1) & ~(ALIGN - 1);
            u64 free_bytes = 0;
            u64 longest = 0;
            for (size_t last = first; last < free_chunks.size(); last++) {
                const u64 chunk_begin = std::max(free_chunks[last].first, begin);
                if (free_chunks[last].second <= chunk_begin)
                    break;
                const u64 end = std::min(free_chunks[last].second, chunk_begin + (preferred_pool - free_bytes)) & ~(ALIGN - 1);
                if (end <= chunk_begin)
                    continue;
                free_bytes += end - chunk_begin;
                longest = std::max(longest, end - chunk_begin);
                if (end - begin - free_bytes > MAX_GAPS)
                    break;
                if (free_bytes > best_free || (free_bytes == best_free && longest > best_longest)) {
                    best_free = free_bytes;
                    best_longest = longest;
                    base = begin;
                    want = end - begin;
                }
                if (free_bytes >= preferred_pool)
                    break;
                // the next chunk needs all of this one
                free_bytes += free_chunks[last].second - end;
            }
        }
        if (best_free < MIN_POOL || want + HOST_HEAP_RESERVE > committed_heap) {
            LOG_CRITICAL("Stack region [0x{:X}+0x{:X}] largest free chunk 0x{:X} is too small", stack_a, stack_s, best_size);
            return false;
        }
        LOG_WARN("No free chunk of {} MiB in the Stack region (largest {} MiB): using {} MiB in several chunks",
            MIN_POOL >> 20, best_size >> 20, best_free >> 20);
    }

    virtmemLock();
    g_switch_mem_reservation = virtmemAddReservation(reinterpret_cast<void *>(base), want);
    virtmemUnlock();
    if (!g_switch_mem_reservation) {
        LOG_CRITICAL("virtmemAddReservation(0x{:X}, 0x{:X}) failed", base, want);
        return false;
    }
    g_switch_base = reinterpret_cast<void *>(base);
    g_switch_host_size = want;
    LOG_INFO("Host backing reserved at 0x{:X} (0x{:X}); Stack region [0x{:X}+0x{:X}], largest free 0x{:X}; guest space 0x{:X}",
        base, want, stack_a, stack_s, best_size, static_cast<u64>(TOTAL_MEM_SIZE));
    // Pool sized to the host backing; the guest->slot map spans the full guest space.
    if (switch_pool_init(want, static_cast<uint32_t>(TOTAL_MEM_SIZE / STANDARD_PAGE_SIZE))) {
        if (spans_chunks) {
            const std::lock_guard<std::mutex> lock(g_switch_pool_mutex);
            u64 free_from = base;
            const auto block_until = [&](const u64 end) {
                for (; free_from < end; free_from += STANDARD_PAGE_SIZE)
                    switch_pool_block_slot(static_cast<uint32_t>((free_from - base) / STANDARD_PAGE_SIZE));
            };
            for (const auto &[begin, end] : free_chunks) {
                if (end <= base)
                    continue;
                block_until(std::min(begin, base + want));
                free_from = std::max(free_from, end);
            }
            block_until(base + want);
        }
        return true;
    }

    // Keep reservation and physical backing transactional: a later retry must
    // not mistake a bare address-space reservation for a usable guest pool.
    virtmemLock();
    virtmemRemoveReservation(g_switch_mem_reservation);
    virtmemUnlock();
    g_switch_mem_reservation = nullptr;
    g_switch_base = nullptr;
    g_switch_host_size = 0;
    return false;
#endif
}

bool switch_release_page_table_region() {
    std::lock_guard<std::mutex> lock(g_switch_pool_mutex);
    bool aliases_released = true;

    // First unmap any pool pages still aliased into the reservation (svcMapMemory),
    // so no kernel mappings linger in the Stack region: hbloader lays the next
    // NRO's stacks there and faults (0xD401) on a leftover alias. host and src are
    // both indexed by pool slot, so a contiguous run of committed slots unmaps in a
    // single call. Install runs no guest code, so in practice this loop is empty.
#ifdef __SWITCH2__
    switch_restore_null_page();
#else
    if (g_switch_base && g_switch_pool) {
        const size_t pool_pages = g_switch_pool_guest.size();
        for (size_t pp = 0; pp < pool_pages;) {
            if (g_switch_pool_guest[pp] < 0) {
                pp++;
                continue;
            }
            size_t runlen = 1;
            while (pp + runlen < pool_pages && g_switch_pool_guest[pp + runlen] >= 0)
                runlen++;
            uint8_t *const host = static_cast<uint8_t *>(g_switch_base) + pp * 0x1000;
            void *const src = g_switch_pool + pp * 0x1000;
            const Result rc = svcUnmapMemory(host, src, runlen * 0x1000);
            if (R_FAILED(rc)) {
                LOG_ERROR("release: svcUnmapMemory failed for pool slots {}-{}: 0x{:X}",
                    pp, pp + runlen, rc);
                aliases_released = false;
            } else {
                for (size_t k = 0; k < runlen; ++k) {
                    const int32_t gp = g_switch_pool_guest[pp + k];
                    if (gp >= 0 && static_cast<size_t>(gp) < g_switch_guest_pool.size())
                        g_switch_guest_pool[gp] = -1;
                    g_switch_pool_guest[pp + k] = -1;
                }
            }
            pp += runlen;
        }
    }
#endif

    if (!aliases_released) {
        LOG_ERROR("Guest page-table pool retained because one or more aliases are still live");
        return false;
    }

    if (g_switch_mem_reservation) {
        virtmemLock();
        virtmemRemoveReservation(g_switch_mem_reservation);
        virtmemUnlock();
        g_switch_mem_reservation = nullptr;
    }
    if (g_switch_pool) {
        free(g_switch_pool);
        g_switch_pool = nullptr;
    }
    g_switch_pool_runs.clear();
    g_switch_pool_free_pages = 0;
    g_switch_guest_pool.clear();
    g_switch_pool_guest.clear();
    g_switch_pool_ready = false;
    g_switch_pool_cleanup_failed = false;
    g_switch_base = nullptr;
    g_switch_host_size = 0;
    LOG_INFO("Guest page-table reservation + pool released.");
    return true;
}

// Release guest memory before chainloading the launcher.
void switch_release_guest_region() {
    if (!switch_release_page_table_region())
        LOG_ERROR("Switch page-table pool final cleanup was incomplete; backing retained for retry");
}
#endif

bool init(MemState &state, const bool use_page_table) {
#ifdef _WIN32
    SYSTEM_INFO system_info = {};
    GetSystemInfo(&system_info);
    state.host_page_size = system_info.dwPageSize;
#elif defined(__SWITCH__)
    state.host_page_size = 0x1000; // Horizon page size is 4 KiB.
#else
    state.host_page_size = static_cast<int>(sysconf(_SC_PAGESIZE));
#endif

    assert(state.host_page_size >= 4096); // Limit imposed by Unicorn.

    state.invalid_access_logged.clear();

    void *preferred_address = reinterpret_cast<void *>(1ULL << 34);

#ifdef _WIN32
    state.memory = Memory(static_cast<uint8_t *>(VirtualAlloc(preferred_address, TOTAL_MEM_SIZE, MEM_RESERVE, PAGE_NOACCESS)), delete_memory);
    if (!state.memory) {
        // fallback
        state.memory = Memory(static_cast<uint8_t *>(VirtualAlloc(nullptr, TOTAL_MEM_SIZE, MEM_RESERVE, PAGE_NOACCESS)), delete_memory);

        if (!state.memory) {
            LOG_CRITICAL("VirtualAlloc failed: {}", get_error_msg());
            return false;
        }
    }
#elif defined(VITA3K_IDENTITY_MEMORY)
    (void)preferred_address;
    if (!switch_reserve_guest_region())
        return false;
    // No base: a guest address is the host address (see Ptr::get).
    state.memory = Memory(nullptr, delete_memory);
    g_identity_state = &state;
    g_switch_commit_failed = false;
#elif defined(__SWITCH__)
    (void)preferred_address;
    // The pool is normally reserved during bootstrap. Retry here so a transient
    // early reservation failure never prevents a game from launching.
    if (!switch_reserve_guest_region())
        return false;
    state.memory = Memory(static_cast<uint8_t *>(g_switch_base), delete_memory);
    g_switch_commit_failed = false;
#else
    // http://man7.org/linux/man-pages/man2/mmap.2.html
    const int prot = PROT_NONE;
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    const int fd = 0;
    const off_t offset = 0;
    // preferred_address is only a hint for mmap, if it can't use it, the kernel will choose itself the address
    state.memory = Memory(static_cast<uint8_t *>(mmap(preferred_address, TOTAL_MEM_SIZE, prot, flags, fd, offset)), delete_memory);
    if (state.memory.get() == MAP_FAILED) {
        LOG_CRITICAL("mmap failed {}", get_error_msg());
        return false;
    }
#endif

    const size_t table_length = TOTAL_MEM_SIZE / STANDARD_PAGE_SIZE;
    state.alloc_table = AllocPageTable(new AllocMemPage[table_length]);
    memset(state.alloc_table.get(), 0, sizeof(AllocMemPage) * table_length);

    state.allocator.set_maximum(table_length);

#ifdef VITA3K_IDENTITY_MEMORY
    // Only the window can hold guest memory: everything outside it (but the
    // null page, allocated below) is marked used for good.
    state.allocator.allocate_at(1, static_cast<uint32_t>(IDENTITY_BASE / STANDARD_PAGE_SIZE) - 1);
    state.allocator.allocate_at(static_cast<uint32_t>(IDENTITY_END / STANDARD_PAGE_SIZE),
        static_cast<uint32_t>(table_length - IDENTITY_END / STANDARD_PAGE_SIZE));
    state.use_page_table = false;
#elif defined(__SWITCH__)
    // Switch guest memory is backed by a non-linear low-memory pool, so the CPU
    // always uses Dynarmic's established page-table path.
    state.use_page_table = true;
#else
    state.use_page_table = use_page_table;
#endif
    if (state.use_page_table) {
        state.page_table = PageTable(new PagePtr[TOTAL_MEM_SIZE / KiB(4)]);
#ifdef __SWITCH__
        std::fill_n(state.page_table.get(), TOTAL_MEM_SIZE / KiB(4), SWITCH_UNBACKED_PAGE);
#else
        // Default: identity (host == state.memory + addr) for as-yet-uncommitted pages.
        std::fill_n(state.page_table.get(), TOTAL_MEM_SIZE / KiB(4), state.memory.get());
#endif
    }

    const auto handler = [&state](uint8_t *addr, bool write) noexcept {
        return handle_access_violation(state, addr, write);
    };
    register_access_violation_handler(handler);

    const Address null_address = alloc_inner(state, 0, state.host_page_size / STANDARD_PAGE_SIZE, "null");
    assert(null_address == 0);
#ifdef __SWITCH__
    const uint32_t null_page_count = state.host_page_size / STANDARD_PAGE_SIZE;
    const bool null_allocation_succeeded = state.allocator.free_slot_count(0, null_page_count) == 0;
    if (!null_allocation_succeeded || g_switch_commit_failed) {
        LOG_CRITICAL("Guest memory backing is unavailable — cannot launch (see svcMapPhysicalMemory diagnostic above).");
        return false;
    }
#endif
#ifdef _WIN32
    DWORD old_protect = 0;
    const BOOL ret = VirtualProtect(state.memory.get(), state.host_page_size, PAGE_NOACCESS, &old_protect);
    LOG_CRITICAL_IF(!ret, "VirtualAlloc failed: {}", get_error_msg());
#elif defined(VITA3K_IDENTITY_MEMORY)
    // The null page is host address 0, which is never mapped.
#elif defined(__SWITCH2__)
    g_switch_null_host = state.page_table[0];
    svcSetMemoryPermission(g_switch_null_host, state.host_page_size, Perm_None);
#elif defined(__SWITCH__)
    svcSetMemoryPermission(state.memory.get(), state.host_page_size, Perm_None);
#else
    const int ret = mprotect(state.memory.get(), state.host_page_size, PROT_NONE);
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
#endif

    return true;
}

static void delete_memory(uint8_t *memory) {
    if (memory != nullptr) {
#ifdef _WIN32
        const BOOL ret = VirtualFree(memory, 0, MEM_RELEASE);
        assert(ret);
#elif defined(__SWITCH__)
        // The reservation and its aliased backing pool span the whole process,
        // not one game session. switch_release_guest_region() must retain the
        // base so it can svcUnmapMemory every alias before free(g_switch_pool).
        // Clearing it here made settings/return/exit skip the unmap pass and
        // free an inaccessible Alias source, causing a Data Abort at pool base.
        (void)memory;
#else
        munmap(memory, TOTAL_MEM_SIZE);
#endif
    }
}

bool is_valid_addr(const MemState &state, Address addr) {
#ifdef VITA3K_IDENTITY_MEMORY
    // The pages outside the window are marked used only to keep them free of
    // guest allocations: they are not guest memory.
    if (!identity_in_window(addr, 1))
        return false;
#endif
    const uint32_t page_num = addr / STANDARD_PAGE_SIZE;
    return addr && state.allocator.free_slot_count(page_num, page_num + 1) == 0;
}

bool is_valid_addr_range(const MemState &state, Address start, Address end) {
    if (end < start)
        return false;
    return is_valid_addr_range_size(state, start, static_cast<uint64_t>(end) - start);
}

bool is_valid_addr_range_size(const MemState &state, const Address start, const uint64_t size) {
    if (size == 0)
        return true;

    if (static_cast<uint64_t>(start) >= TOTAL_MEM_SIZE
        || size > TOTAL_MEM_SIZE - static_cast<uint64_t>(start))
        return false;
#ifdef VITA3K_IDENTITY_MEMORY
    if (!identity_in_window(start, size))
        return false;
#endif
    const uint64_t end = static_cast<uint64_t>(start) + size;

    const uint32_t start_page = start / STANDARD_PAGE_SIZE;
    const uint32_t end_page = static_cast<uint32_t>((end + STANDARD_PAGE_SIZE - 1) / STANDARD_PAGE_SIZE);
    return state.allocator.free_slot_count(start_page, end_page) == 0;
}

// Whether the len bytes at addr are all mapped
bool is_valid_addr_len(const MemState &state, Address addr, uint32_t len) {
    // An empty range reads nothing
    if (len == 0)
        return true;
    // The null pages are reserved, not guest memory
    if (addr < state.host_page_size)
        return false;
#ifdef VITA3K_IDENTITY_MEMORY
    if (!identity_in_window(addr, len))
        return false;
#endif
    const uint64_t end = static_cast<uint64_t>(addr) + len;
    if (end > (UINT64_C(1) << 32))
        return false;
    const uint32_t start_page = addr / STANDARD_PAGE_SIZE;
    const uint32_t end_page = static_cast<uint32_t>((end + STANDARD_PAGE_SIZE - 1) / STANDARD_PAGE_SIZE);
    return state.allocator.free_slot_count(start_page, end_page) == 0;
}

// The bytes from addr to the end of its page, at most left
static uint32_t page_chunk(Address addr, uint32_t left) {
    return std::min(left, STANDARD_PAGE_SIZE - addr % STANDARD_PAGE_SIZE);
}

uint32_t host_run_len(const MemState &state, Address addr, uint32_t size) {
    if (!state.use_page_table)
        return size;
    // Pages with the same table entry are one run of host memory
    const uint32_t first_page = addr / STANDARD_PAGE_SIZE;
    uint32_t len = page_chunk(addr, size);
    for (uint32_t page = first_page + 1; len < size && page < TOTAL_MEM_SIZE / STANDARD_PAGE_SIZE && state.page_table[page] == state.page_table[first_page]; page++)
        len += std::min(size - len, STANDARD_PAGE_SIZE);
    return len;
}

bool copy_from_guest(const MemState &state, void *dst, Address src, uint32_t size) {
    if (!is_valid_addr_len(state, src, size))
        return false;
    // Each page can have its own host memory
    for (uint32_t copied = 0; copied < size;) {
        const Address addr = src + copied;
        const uint32_t count = page_chunk(addr, size - copied);
        std::memcpy(static_cast<uint8_t *>(dst) + copied, Ptr<const uint8_t>(addr).get(state), count);
        copied += count;
    }
    return true;
}

bool copy_to_guest(const MemState &state, Address dst, const void *src, uint32_t size) {
    for (uint32_t copied = 0; copied < size;) {
        const Address addr = dst + copied;
        const uint32_t count = page_chunk(addr, size - copied);
        if (!is_valid_addr_len(state, addr, count))
            return false;
        std::memcpy(Ptr<uint8_t>(addr).get(state), static_cast<const uint8_t *>(src) + copied, count);
        copied += count;
    }
    return true;
}

int strncpy_from_guest(const MemState &state, char *dst, Address src, uint32_t max) {
    for (uint32_t copied = 0; copied < max;) {
        const Address addr = src + copied;
        const uint32_t count = page_chunk(addr, max - copied);
        if (!is_valid_addr_len(state, addr, count))
            return -1;
        const char *const chunk = Ptr<const char>(addr).get(state);
        if (const void *const end = std::memchr(chunk, '\0', count)) {
            const uint32_t length = static_cast<uint32_t>(static_cast<const char *>(end) - chunk);
            std::memcpy(dst + copied, chunk, length + 1);
            return static_cast<int>(copied + length);
        }
        std::memcpy(dst + copied, chunk, count);
        copied += count;
    }
    return static_cast<int>(max);
}

// Maps page_count pages from start_page on, which must be free
static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, const char *name) {
    // No pages, from a size of 0 or one that wrapped when rounded up to pages, would reserve nothing
    if (page_count == 0)
        return 0;
    if (state.allocator.allocate_at(start_page, page_count) < 0)
        return 0;
    const uint32_t page_num = start_page;

    const uint32_t size = page_count * STANDARD_PAGE_SIZE;
    const Address addr = page_num * STANDARD_PAGE_SIZE;

    const Address commit_start = align_down(addr, state.host_page_size);
    const Address commit_end = align(addr + size, state.host_page_size);
    const uint32_t commit_size = commit_end - commit_start;
#ifdef VITA3K_IDENTITY_MEMORY
    uint8_t *const commit_ptr = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(commit_start));
#else
    uint8_t *const commit_ptr = &state.memory[commit_start];
#endif

    // Make memory chunk available to access
#ifdef _WIN32
    const void *const ret = VirtualAlloc(commit_ptr, commit_size, MEM_COMMIT, PAGE_READWRITE);
    LOG_CRITICAL_IF(!ret, "VirtualAlloc failed: {}", get_error_msg());
#elif defined(VITA3K_IDENTITY_MEMORY)
    // The null page is the one allocation outside the window; it stays unbacked.
    if (identity_in_window(commit_start, commit_size)) {
        if (!identity_commit(commit_start, commit_size, name)
            || !identity_make_writable(commit_start, static_cast<uint64_t>(commit_start) + commit_size)) {
            state.allocator.free(page_num, page_count);
            g_switch_commit_failed = true;
            return 0;
        }
        std::memset(commit_ptr + (addr - commit_start), 0, size);
    }
#elif defined(__SWITCH__)
    // Back each guest page with a low host page from the pool, and point the
    // guest page at it via the page table. The guest address (which may be far
    // above the mappable Stack region, e.g. 0x81000000) is thereby decoupled
    // from the low host address svcMapMemory requires.
    (void)commit_ptr; // host address comes from the pool, not state.memory + addr
    std::lock_guard<std::mutex> lock(g_switch_pool_mutex);
    const uint32_t gp0 = commit_start / STANDARD_PAGE_SIZE;
    const uint32_t npages = commit_size / STANDARD_PAGE_SIZE;
    // Count pages still needing backing (normally all of them for a fresh alloc).
    uint32_t need = 0;
    for (uint32_t i = 0; i < npages; i++)
        if (g_switch_guest_pool[gp0 + i] < 0)
            need++;
    if (need != npages) {
        // A free allocator range must never retain page-table backing. Mixing
        // old slots with a new contiguous pool run breaks the host-contiguity
        // guarantee used by bulk memcpy/memset and can expose stale title RAM.
        LOG_CRITICAL("Guest allocation '{}' at 0x{:X} overlaps {} stale mapped page(s)",
            name, addr, npages - need);
        state.allocator.free(page_num, page_count);
        g_switch_commit_failed = true;
        return 0;
    }
    if (need > 0) {
        // One contiguous run backs the whole allocation, so bulk memcpy/memset
        // across its guest pages map to contiguous host pages.
        // The Switch kernel places thread TLS/stacks inside our reservation (it
        // ignores virtmemAddReservation), so a run's destination can collide with a
        // stray mapping and svcMapMemory fails (0xD401). On failure, free the run,
        // permanently BLOCK the exact slots the stray mapping occupies, and retry
        // with a different run — the pool has plenty free, it is just fragmented by
        // a few stray pages. Bounded so a genuinely-full pool still fails cleanly.
        // (Each svcMapMemory is one kernel block; hbloader apps have
        // SystemResourceSize=0, so map the whole run in a single call.)
        uint32_t run = UINT32_MAX;
        bool mapped = false;
        int total_blocked = 0;
#ifdef __SWITCH2__
        run = switch_pool_alloc_run(need);
        mapped = run != UINT32_MAX;
#else
        for (int attempt = 0; attempt < 128 && !mapped; attempt++) {
            run = switch_pool_alloc_run(need);
            if (run == UINT32_MAX)
                break; // no contiguous run of `need` pages left
            uint8_t *const try_host = state.memory.get() + static_cast<size_t>(run) * STANDARD_PAGE_SIZE;
            void *const try_src = g_switch_pool + static_cast<size_t>(run) * STANDARD_PAGE_SIZE;
            const Result ret = svcMapMemory(try_host, try_src, static_cast<size_t>(need) * STANDARD_PAGE_SIZE);
            if (R_SUCCEEDED(ret)) {
                mapped = true;
                break;
            }
            switch_pool_free_run(run, need);
            // Walk the destination; block every slot that is not Unmapped (type 0)
            // so the next attempt routes around the stray kernel mapping.
            const u64 dst_begin = reinterpret_cast<u64>(try_host);
            const u64 dst_end = dst_begin + static_cast<u64>(need) * STANDARD_PAGE_SIZE;
            const u64 res_base = reinterpret_cast<u64>(state.memory.get());
            int blocked_here = 0;
            for (u64 q = dst_begin; q < dst_end;) {
                MemoryInfo mi = {};
                u32 pi = 0;
                if (R_FAILED(svcQueryMemory(&mi, &pi, q)))
                    break;
                const u64 seg_end = mi.addr + mi.size;
                if ((mi.type & 0xFF) != 0) {
                    u64 b = mi.addr > dst_begin ? mi.addr : dst_begin;
                    const u64 be = seg_end < dst_end ? seg_end : dst_end;
                    for (; b < be; b += STANDARD_PAGE_SIZE) {
                        switch_pool_block_slot(static_cast<uint32_t>((b - res_base) / STANDARD_PAGE_SIZE));
                        blocked_here++;
                    }
                }
                if (seg_end <= q)
                    break;
                q = seg_end;
            }
            total_blocked += blocked_here;
            if (blocked_here == 0) {
                // Failed with nothing stray in the dst — not a collision we can route
                // around; stop instead of spinning.
                LOG_CRITICAL("svcMapMemory({}, {} pages) failed rc=0x{:X}, no stray dst mapping to block",
                    static_cast<void *>(try_host), need, ret);
                break;
            }
        }
#endif
        if (!mapped) {
            LOG_CRITICAL("Guest pool: could not map {} pages for guest 0x{:X} (free {} pages) after blocking {} stray reservation slot(s)",
                need, gp0 * STANDARD_PAGE_SIZE, g_switch_pool_free_pages, total_blocked);
            spdlog::default_logger()->flush();
            g_switch_commit_failed = true;
            state.allocator.free(page_num, page_count);
            return 0;
        }
        if (total_blocked > 0)
            LOG_INFO("Guest pool: routed a {}-page alloc around {} stray reservation slot(s)", need, total_blocked);
        uint8_t *const run_host = state.memory.get() + static_cast<size_t>(run) * STANDARD_PAGE_SIZE;
        std::memset(run_host, 0, static_cast<size_t>(need) * STANDARD_PAGE_SIZE);
        // Point each still-unbacked guest page at the next slot of the run.
        uint32_t j = 0;
        for (uint32_t i = 0; i < npages; i++) {
            const uint32_t gp = gp0 + i;
            if (g_switch_guest_pool[gp] >= 0)
                continue; // already backed (keeps its existing slot)
            const uint32_t pp = run + j;
            j++;
            g_switch_guest_pool[gp] = static_cast<int32_t>(pp);
            g_switch_pool_guest[pp] = static_cast<int32_t>(gp); // reverse: host->guest
            // page_table[gp] + guest_addr == host page (see Ptr::get).
            state.page_table[gp] = (state.memory.get() + static_cast<size_t>(pp) * STANDARD_PAGE_SIZE) - static_cast<size_t>(gp) * STANDARD_PAGE_SIZE;
        }
    }
#else
    const int ret = mprotect(commit_ptr, commit_size, PROT_READ | PROT_WRITE);
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
#endif
#ifndef __SWITCH__
    std::memset(&state.memory[addr], 0, size);
#endif

    AllocMemPage &page = state.alloc_table[page_num];
    assert(!page.allocated);
    page.allocated = 1;
    page.size = page_count;

    if (PAGE_NAME_TRACKING) {
        state.page_name_map.emplace(page_num, name);
    }

#ifdef TRACY_ENABLE
    if (TracyIsConnected) {
        TracyAllocN(reinterpret_cast<void *>(static_cast<uintptr_t>(addr)), size, guest_memory_pool_name);
        const uint32_t total_allocated = (state.allocator.max_offset * STANDARD_PAGE_SIZE) - mem_available(state);
        TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);
        TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_allocated));
    }
#endif

    return addr;
}

Address alloc_aligned(MemState &state, uint32_t size, const char *name, unsigned int alignment, Address start_addr) {
    if (alignment == 0)
        return alloc(state, size, name, start_addr);
    // An empty block keeps one page
    const Address start = std::max(start_addr, STANDARD_PAGE_SIZE);
    return alloc_first_fit(state, start, 0 - start, std::max(size, STANDARD_PAGE_SIZE), alignment, name);
}

static void align_to_page(MemState &state, Address &addr, Address &size) {
    const Address end = align(addr + size, STANDARD_PAGE_SIZE);
    addr = align_down(addr, STANDARD_PAGE_SIZE);
    size = end - addr;
}

static void note_protected_pages(MemState &state, Address addr, uint32_t size, bool is_protected) {
    if (size == 0)
        return;
    const Address first = align_down(addr, state.host_page_size);
    const Address last = align_down(addr + size - 1, state.host_page_size);
    const std::lock_guard<std::mutex> lock(state.protected_pages_mutex);
    for (Address page = first;; page += state.host_page_size) {
        if (is_protected)
            state.protected_pages.insert(page);
        else
            state.protected_pages.erase(page);
        if (page == last)
            break;
    }
}

void unprotect_inner(MemState &state, Address addr, uint32_t size) {
    if (LOG_PROTECT) {
        fmt::print("Unprotect: {} {}\n", log_hex(addr), size);
    }
#ifdef VITA3K_IDENTITY_MEMORY
    identity_protect(addr, size, MemPerm::ReadWrite);
    // protect_inner() noted the pages; they are writable again.
    note_protected_pages(state, addr, size, false);
    return;
#endif
    uint8_t *addr_ptr = state.use_page_table ? state.page_table[addr / KiB(4)] : state.memory.get();
    if (!addr_ptr)
        return;

    uint8_t *target = &addr_ptr[addr];
    uint8_t *aligned_start = reinterpret_cast<uint8_t *>(
        align_down(reinterpret_cast<uintptr_t>(target), state.host_page_size));
    uint8_t *aligned_end = reinterpret_cast<uint8_t *>(align(reinterpret_cast<uintptr_t>(target + size), state.host_page_size));
    size_t aligned_size = aligned_end - aligned_start;

#ifdef _WIN32
    DWORD old_protect = 0;
    const BOOL ret = VirtualProtect(aligned_start, aligned_size, PAGE_READWRITE, &old_protect);
    LOG_CRITICAL_IF(!ret, "VirtualAlloc failed: {}", get_error_msg());
    if (ret)
        note_protected_pages(state, addr, size, false);
#elif defined(__SWITCH__)
    // Horizon has no resumable access-violation handler. Guest backing remains
    // writable and protection is advisory on this platform.
    (void)aligned_start;
    (void)aligned_size;
    // protect_inner() tracks the pages on every platform, so untrack them to match
    note_protected_pages(state, addr, size, false);
#else
    const int ret = mprotect(aligned_start, aligned_size, PROT_READ | PROT_WRITE);
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
    if (ret != -1)
        note_protected_pages(state, addr, size, false);
#endif
}

void protect_inner(MemState &state, Address addr, uint32_t size, const MemPerm perm) {
    // The fault handler answers only for pages noted here (a fault on a page
    // another thread has already lifted is just retried).
    note_protected_pages(state, addr, size, true);
#ifdef VITA3K_IDENTITY_MEMORY
    // Only write protection is real (write tracking above); other protections
    // stay advisory, as before.
    if (perm == MemPerm::ReadOnly)
        identity_protect(addr, size, perm);
    return;
#endif
    uint8_t *addr_ptr = state.use_page_table ? state.page_table[addr / KiB(4)] : state.memory.get();
    if (!addr_ptr)
        return;

    uint8_t *target = &addr_ptr[addr];
    uint8_t *aligned_start = reinterpret_cast<uint8_t *>(
        align_down(reinterpret_cast<uintptr_t>(target), state.host_page_size));
    uint8_t *aligned_end = reinterpret_cast<uint8_t *>(align(reinterpret_cast<uintptr_t>(target + size), state.host_page_size));
    size_t aligned_size = aligned_end - aligned_start;

#ifdef _WIN32
    DWORD old_protect = 0;
    const BOOL ret = VirtualProtect(aligned_start, aligned_size, (perm == MemPerm::None) ? PAGE_NOACCESS : ((perm == MemPerm::ReadOnly) ? PAGE_READONLY : PAGE_READWRITE), &old_protect);
    LOG_CRITICAL_IF(!ret, "VirtualAlloc failed: {}", get_error_msg());
#elif defined(__SWITCH__)
    // Horizon has no resumable page-fault path. Generic Vita/kernel protections
    // remain advisory here.
    (void)perm;
    (void)aligned_start;
    (void)aligned_size;
#else
    const int ret = mprotect(aligned_start, aligned_size, (perm == MemPerm::None) ? PROT_NONE : ((perm == MemPerm::ReadOnly) ? PROT_READ : (PROT_READ | PROT_WRITE)));
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
#endif
}

bool handle_access_violation(MemState &state, uint8_t *addr, bool write) noexcept {
    const uintptr_t memory_addr = reinterpret_cast<uintptr_t>(state.memory.get());
    const uintptr_t fault_addr = reinterpret_cast<uintptr_t>(addr);

    Address vaddr = 0;
    const std::unique_lock<std::mutex> lock(state.protect_mutex);
    if (fault_addr < memory_addr || fault_addr >= memory_addr + TOTAL_MEM_SIZE) {
        if (state.use_page_table) {
            // this may come from an external mapping
            uintptr_t addr_val = std::bit_cast<uintptr_t>(addr);
            auto it = state.external_mapping.lower_bound(addr_val);
            if (it != state.external_mapping.end() && addr_val < it->first + it->second.size) {
                vaddr = static_cast<Address>(addr_val - it->first + it->second.address);
            } else {
                return false;
            }
        } else {
            return false;
        }
    } else {
        vaddr = static_cast<Address>(fault_addr - memory_addr);
    }

    if (!is_valid_addr(state, vaddr)) {
        return false;
    }
    if (LOG_PROTECT) {
        fmt::print("Access: {}\n", log_hex(vaddr));
    }

    {
        const std::lock_guard<std::mutex> pages_lock(state.protected_pages_mutex);
        const Address page = align_down(vaddr, state.host_page_size);
        if (page != 0 && !state.protected_pages.contains(page))
            return true;
    }

    auto it = state.protect_tree.lower_bound(vaddr);
    if (it == state.protect_tree.end()) {
        // HACK: keep going
        unprotect_inner(state, align_down(vaddr, state.host_page_size), state.host_page_size);
        LOG_CRITICAL("Unhandled write protected region was valid. Address=0x{:X}", vaddr);
        return true;
    }

    ProtectSegmentInfo &info = it->second;
    if (vaddr < it->first || vaddr >= it->first + info.size) {
        // HACK: keep going
        unprotect_inner(state, align_down(vaddr, state.host_page_size), state.host_page_size);
        LOG_CRITICAL("Unhandled write protected region was valid. Address=0x{:X}", vaddr);
        return true;
    }

    Address previous_beg = it->first;
    for (auto &[block_addr, block] : info.blocks) {
        block.callback(vaddr, write);
    }

    unprotect_inner(state, it->first, info.size);
    state.protect_tree.erase(it);

    return true;
}

bool add_protect(MemState &state, Address addr, const uint32_t size, const MemPerm perm,
    const ProtectCallback &callback, uint64_t *out_id) {
    const std::lock_guard<std::mutex> lock(state.protect_mutex);
    ProtectSegmentInfo protect(size, perm);
    align_to_page(state, addr, protect.size);
    const Address req_addr = addr;
    const uint32_t req_size = protect.size;

    ProtectBlockInfo block;
    block.size = size;
    block.callback = callback;
    block.id = state.next_protect_id++;
    if (out_id)
        *out_id = block.id;

    protect.blocks.emplace(addr, std::move(block));

    // the address moves down with a segment that starts before it
    const Address end = addr + protect.size;
    auto it = state.protect_tree.lower_bound(addr);
    if (it == state.protect_tree.end() || it->first + it->second.size <= addr) {
        if (it == state.protect_tree.begin())
            it = state.protect_tree.end();
        else
            --it;
    }

    bool already_covered = false;
    bool perm_upgraded = false;
    while (it != state.protect_tree.end() && it->first < end) {
        const MemPerm merged_perm = most_restrictive_perm(protect.perm, it->second.perm);
        if (merged_perm != it->second.perm)
            perm_upgraded = true;
        if (it->first <= req_addr && it->first + it->second.size >= end && merged_perm == it->second.perm)
            already_covered = true;

        const Address start = std::min(it->first, addr);
        protect.size = std::max(it->first + it->second.size, addr + protect.size) - start;
        addr = start;
        // Merge the smaller tree into the larger one to avoid O(N log N) rebuilds on repeated overlaps.
        if (it->second.blocks.size() > protect.blocks.size())
            protect.blocks.swap(it->second.blocks);
        protect.blocks.merge(it->second.blocks); // transfer blocks to the new protect
        protect.perm = merged_perm;

        if (it == state.protect_tree.begin()) {
            state.protect_tree.erase(it);
            break;
        }

        // protect tree is in reverse order, so decrease it
        state.protect_tree.erase(it--);
    }

    if (perm_upgraded)
        protect_inner(state, addr, protect.size, protect.perm);
    else if (!already_covered)
        protect_inner(state, req_addr, req_size, protect.perm);

    state.protect_tree.emplace(addr, std::move(protect));
    return true;
}

void remove_protect(MemState &state, Address addr, uint64_t id) {
    if (id == 0)
        return;
    const std::lock_guard<std::mutex> lock(state.protect_mutex);
    addr = align_down(addr, state.host_page_size);
    auto it = state.protect_tree.lower_bound(addr);
    if (it == state.protect_tree.end() || addr < it->first || addr >= it->first + it->second.size)
        return;

    auto &blocks = it->second.blocks;
    const auto [first, last] = blocks.equal_range(addr);
    for (auto bit = first; bit != last; ++bit) {
        if (bit->second.id == id) {
            blocks.erase(bit);
            break;
        }
    }
    if (blocks.empty()) {
        unprotect_inner(state, it->first, it->second.size);
        state.protect_tree.erase(it);
    }
}

void prepare_guest_write(MemState &state, Address addr, uint32_t size) {
#ifdef VITA3K_IDENTITY_MEMORY
    if (!size || !identity_in_window(addr, size))
        return;
    const uint64_t end = static_cast<uint64_t>(addr) + size;
    for (uint64_t at = addr & ~0xFFFull; at < end;) {
        MemoryInfo info = {};
        u32 page_info = 0;
        if (R_FAILED(svcQueryMemory(&info, &page_info, at)) || !info.size)
            return;
        const uint64_t block_end = std::min<uint64_t>(end, info.addr + info.size);
        if ((info.type & 0xFF) == IDENTITY_DATA_TYPE && info.perm == Perm_R) {
            // As a write fault on each page would: every protection in the range
            // is told (textures and buffers marked dirty) and lifted, then the
            // rest made writable. Telling only the first page's protection left
            // others in the range writable but still believed clean.
            for (uint64_t page = at; page < block_end; page += 0x1000)
                handle_access_violation(state, reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(page)), true);
            identity_set_data_permission(at, block_end, Perm_Rw);
        }
        at = block_end;
    }
#else
    (void)state;
    (void)addr;
    (void)size;
#endif
}

bool is_protecting(MemState &state, Address addr, MemPerm *perm) {
    const std::lock_guard<std::mutex> lock(state.protect_mutex);
    auto ite = state.protect_tree.lower_bound(addr);

    if (ite != state.protect_tree.end() && addr < ite->first + ite->second.size) {
        if (perm)
            *perm = ite->second.perm;

        return true;
    }

    return false;
}

#ifdef __SWITCH__
// Point every page of [dst, dst+size) at the host backing of [src, src+size),
// so both guest ranges read and write the same bytes.
bool add_page_alias(MemState &mem, Address dst, Address src, uint32_t size) {
    if (!mem.use_page_table || ((dst | src | size) & (KiB(4) - 1)) != 0)
        return false;
    // Checked up front so a failure leaves the destination untouched rather than
    // half-aliased.
    for (uint32_t off = 0; off < size; off += KiB(4)) {
        if (!mem.page_table[(src + off) / KiB(4)]) {
            LOG_ERROR("add_page_alias: source page 0x{:X} has no host backing", src + off);
            return false;
        }
    }
    for (uint32_t off = 0; off < size; off += KiB(4)) {
        const Address s = src + off;
        const Address d = dst + off;
        uint8_t *const host = mem.page_table[s / KiB(4)] + s;
        mem.page_table[d / KiB(4)] = host - d;
    }
    return true;
}
#endif

void add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr) {
    assert((size & 4095) == 0);
    if (!mem.use_page_table)
        return;

    uintptr_t addr_value = std::bit_cast<uintptr_t>(addr_ptr);
    uint8_t *page_table_entry = addr_ptr - addr;
    // Save the backing this range had before we redirect it (constant across a
    // contiguous allocation on both the flat desktop map and the Switch pool), so
    // remove_external_mapping can restore it without a linear-memory assumption.
    uint8_t *const original_entry = mem.page_table[addr / KiB(4)];
#ifdef __SWITCH__
    const uint32_t block_count = size / KiB(4);
    std::vector<uint8_t *> original_entries(block_count);
    bool original_backing_is_contiguous = true;
    for (uint32_t block = 0; block < block_count; block++) {
        original_entries[block] = mem.page_table[addr / KiB(4) + block];
        original_backing_is_contiguous &= original_entries[block] == original_entry;
    }

    if (original_backing_is_contiguous) {
        // Switch allocations normally come from one contiguous pool run. One
        // bulk copy is substantially cheaper than thousands of 4 KiB memcpys.
        memcpy(addr_ptr, original_entry + addr, size);
        std::fill_n(mem.page_table.get() + addr / KiB(4), block_count, page_table_entry);
    } else {
        for (uint32_t block = 0; block < block_count; block++) {
            const Address block_addr = addr + block * KiB(4);
            memcpy(addr_ptr + block * KiB(4), original_entries[block] + block_addr, KiB(4));
            mem.page_table[block_addr / KiB(4)] = page_table_entry;
        }
    }
#else
    for (int block = 0; block < size / KiB(4); block++) {
        // Read the CURRENT backing THROUGH the page table, not via &mem.memory[addr].
        // The latter is memory_base + addr, which is only the real data on the flat
        // desktop mapping; on the Switch's non-linear pool it lands outside the
        // (smaller) host backing for high guest addresses (e.g. CDRAM 0x60000000 ->
        // base + 0x60000000, well past the reservation) and data-aborts. Going through
        // the page table yields the same flat pointer on desktop and the real pool
        // slot on Switch. (Read the old entry before overwriting it below.)
        const Address block_addr = addr + block * KiB(4);
        const uint8_t *src = mem.page_table[block_addr / KiB(4)] + block_addr;
        // this is not thread write safe, but hopefully not other thread is busy copying while this happens
        memcpy(addr_ptr + block * KiB(4), src, KiB(4));
        mem.page_table[block_addr / KiB(4)] = page_table_entry;
    }
#endif

#ifdef __SWITCH__
    // protect_inner is advisory here, so it never reads the entry; publishing the flat
    // one would briefly expose a page outside the pool to another thread's JIT.
    protect_inner(mem, addr, size, MemPerm::None);
#else
    // set the first page table entry to the original value to be able to call protect_inner
    mem.page_table[addr / KiB(4)] = mem.memory.get();
    protect_inner(mem, addr, size, MemPerm::None);
    mem.page_table[addr / KiB(4)] = page_table_entry;
#endif

    const std::unique_lock<std::mutex> lock(mem.protect_mutex);
    MemExternalMapping mapping{ addr, size, original_entry };
#ifdef __SWITCH__
    mapping.original_entries = std::move(original_entries);
#endif
    mem.external_mapping[addr_value] = std::move(mapping);
}

void remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size) {
    uintptr_t addr_value = std::bit_cast<uintptr_t>(addr_ptr);
    MemExternalMapping mapping;
    if (mem.use_page_table) {
        const std::unique_lock<std::mutex> lock(mem.protect_mutex);
        auto it = mem.external_mapping.find(addr_value);
        assert(it != mem.external_mapping.end());

        mapping = std::move(it->second);
        mem.external_mapping.erase(it);
    } else {
        mapping.address = static_cast<Address>(addr_ptr - mem.memory.get());
        mapping.size = size;
    }

    // remove all protections on this range
    unprotect_inner(mem, mapping.address, mapping.size);
    {
        const std::unique_lock<std::mutex> lock(mem.protect_mutex);
        auto prot_it = mem.protect_tree.lower_bound(mapping.address);
        if (prot_it != mem.protect_tree.end()
            && prot_it->first + prot_it->second.size <= mapping.address) {
            if (prot_it == mem.protect_tree.begin())
                prot_it = mem.protect_tree.end();
            else
                --prot_it;
        }

        while (prot_it != mem.protect_tree.end() && prot_it->first < mapping.address + mapping.size) {
            if (prot_it == mem.protect_tree.begin()) {
                mem.protect_tree.erase(prot_it);
                break;
            }

            mem.protect_tree.erase(prot_it--);
        }
    }

    if (mem.use_page_table) {
        // Restore the backing saved at add time. mem.memory.get() is only the real
        // data on the flat desktop map; on the Switch's non-linear pool it points
        // outside the host backing for high guest addresses and would fault/corrupt.
        // unprotect_inner reads the page table, so put the saved entry back first.
        mem.page_table[mapping.address / KiB(4)] = mapping.original_entry;
        unprotect_inner(mem, mapping.address, mapping.size);
        // copy the (possibly GPU-updated) data back to the real backing and repoint
        // the page table at it.
#ifdef __SWITCH__
        const uint32_t block_count = mapping.size / KiB(4);
        const bool original_backing_is_contiguous = mapping.original_entries.empty()
            || std::all_of(mapping.original_entries.begin(), mapping.original_entries.end(),
                [&](const uint8_t *entry) { return entry == mapping.original_entry; });
        if (original_backing_is_contiguous) {
            memcpy(mapping.original_entry + mapping.address, addr_ptr, mapping.size);
            std::fill_n(mem.page_table.get() + mapping.address / KiB(4), block_count, mapping.original_entry);
        } else {
            for (uint32_t block = 0; block < block_count; block++) {
                const Address block_addr = mapping.address + block * KiB(4);
                uint8_t *const original = mapping.original_entries[block];
                memcpy(original + block_addr, addr_ptr + block * KiB(4), KiB(4));
                mem.page_table[block_addr / KiB(4)] = original;
            }
        }
#else
        for (int block = 0; block < mapping.size / KiB(4); block++) {
            const Address block_addr = mapping.address + block * KiB(4);
            // this is not thread write safe, but hopefully not other thread is busy copying while this happens
            memcpy(mapping.original_entry + block_addr, addr_ptr + block * KiB(4), KiB(4));
            mem.page_table[block_addr / KiB(4)] = mapping.original_entry;
        }
#endif
    }
}

// Allocates from start_addr up to the top of the address space. Page 0 is never free, so the
// search starts past it at the earliest.
Address alloc(MemState &state, uint32_t size, const char *name, Address start_addr) {
    const Address start = std::max(start_addr, STANDARD_PAGE_SIZE);
    return alloc_first_fit(state, start, 0 - start, size, 0, name);
}

Address try_alloc_at(MemState &state, Address address, uint32_t size, const char *name) {
    const std::lock_guard<std::mutex> lock(state.generation_mutex);
    const uint32_t wanted_page = address / STANDARD_PAGE_SIZE;
    size += address % STANDARD_PAGE_SIZE;
    const uint32_t page_count = align(size, STANDARD_PAGE_SIZE) / STANDARD_PAGE_SIZE;
    const Address addr = alloc_inner(state, wanted_page, page_count, name);
    return addr ? address : 0;
}

Address find_free(const MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment) {
    const auto page_count = static_cast<uint32_t>(align(static_cast<uint64_t>(size), STANDARD_PAGE_SIZE) / STANDARD_PAGE_SIZE);
    // Only whole pages inside the range count, and the alignment is at least one page
    const uint64_t first_page = align(static_cast<uint64_t>(base), STANDARD_PAGE_SIZE) / STANDARD_PAGE_SIZE;
    const uint64_t end_page = (static_cast<uint64_t>(base) + range_size) / STANDARD_PAGE_SIZE;
    if (page_count == 0 || end_page <= first_page)
        return 0;
    const auto page_align = static_cast<uint32_t>(std::max<uint64_t>(align(static_cast<uint64_t>(alignment), STANDARD_PAGE_SIZE) / STANDARD_PAGE_SIZE, 1));
    const int page_num = state.allocator.find_aligned(static_cast<uint32_t>(first_page), static_cast<uint32_t>(end_page), page_count, page_align);
    return page_num < 0 ? 0 : static_cast<Address>(page_num) * STANDARD_PAGE_SIZE;
}

Address alloc_first_fit(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, const char *name) {
    const std::lock_guard<std::mutex> lock(state.generation_mutex);
    const Address addr = find_free(state, base, range_size, size, alignment);
    if (!addr)
        return 0;
    return alloc_inner(state, addr / STANDARD_PAGE_SIZE, static_cast<uint32_t>(align(static_cast<uint64_t>(size), STANDARD_PAGE_SIZE) / STANDARD_PAGE_SIZE), name);
}

Block alloc_block(MemState &mem, uint32_t size, const char *name, Address start_addr) {
    const Address address = alloc(mem, size, name, start_addr);
    // A failed allocation owns nothing to free
    if (!address)
        return Block();
    return Block(address, [&mem](Address stack) {
        free(mem, stack);
    });
}

void free(MemState &state, Address address) {
    const std::lock_guard<std::mutex> lock(state.generation_mutex);
    const uint32_t page_num = address / STANDARD_PAGE_SIZE;
    assert(page_num >= 0);

    // A free that arrives after deinit_mem (a game closing) has no table to
    // look in. From Vita3K-Plus (nckstwrt).
    if (!state.alloc_table) {
        LOG_ERROR("Freeing 0x{:X} after guest memory was released", address);
        return;
    }

    AllocMemPage &page = state.alloc_table[page_num];
    if (!page.allocated) {
        // The stale size may span pages now owned by other allocations.
        LOG_CRITICAL("Freeing unallocated page at 0x{:X}", address);
        return;
    }
    const uint32_t allocation_page_count = page.size;
    const Address region_start = page_num * STANDARD_PAGE_SIZE;
    const Address region_end = region_start + allocation_page_count * STANDARD_PAGE_SIZE;

#ifdef __SWITCH__
    if (!switch_decommit_range(state, region_start,
            static_cast<uint64_t>(allocation_page_count) * STANDARD_PAGE_SIZE)) {
        // Leave allocator and allocation metadata intact. The live kernel alias
        // cannot safely be handed to another guest allocation.
        LOG_ERROR("Guest allocation at 0x{:X} retained after page-table unmap failure", region_start);
        return;
    }
#endif

    page.allocated = 0;

    state.allocator.free(page_num, allocation_page_count);
    if (PAGE_NAME_TRACKING) {
        state.page_name_map.erase(page_num);
    }

#ifdef TRACY_ENABLE
    if (TracyIsConnected) {
        TracyFreeN(reinterpret_cast<void *>(static_cast<uintptr_t>(page_num) * STANDARD_PAGE_SIZE), guest_memory_pool_name);
        const uint32_t total_allocated = (state.allocator.max_offset * STANDARD_PAGE_SIZE) - mem_available(state);
        TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);
        TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_allocated));
    }
#endif

#ifndef __SWITCH__
    // On Switch every committed page legitimately remaps its page-table entry to a
    // low host page, so this invariant does not hold.
    assert(!state.use_page_table || state.page_table[address / KiB(4)] == state.memory.get());
#endif
#ifdef __SWITCH__
    // The page-table backend was synchronously decommitted before publishing
    // the range as free above. Its Horizon host page is exactly 4 KiB, so no
    // shared-host-page scan is needed.
    return;
#endif

    Address host_page = align_down(region_start, state.host_page_size);
    Address batch_start = 0;
    uint32_t batch_size = 0;

    while (host_page < region_end) {
        Address host_page_end = host_page + state.host_page_size;
        uint32_t first_guest = host_page / STANDARD_PAGE_SIZE;
        uint32_t last_guest = host_page_end / STANDARD_PAGE_SIZE;

        if (state.allocator.free_slot_count(first_guest, last_guest) == (last_guest - first_guest)) {
            if (batch_size == 0)
                batch_start = host_page;
            batch_size += state.host_page_size;
        } else if (batch_size > 0) {
            uint8_t *memory = &state.memory[batch_start];
#ifdef _WIN32
            const BOOL ret = VirtualFree(memory, batch_size, MEM_DECOMMIT);
            LOG_CRITICAL_IF(!ret, "VirtualFree failed: {}", get_error_msg());
#elif defined(__SWITCH__)
            (void)memory;
            switch_decommit_range(state, batch_start, batch_size);
#else
            int ret = mprotect(memory, batch_size, PROT_NONE);
            LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
            ret = madvise(memory, batch_size, MADV_DONTNEED);
            LOG_CRITICAL_IF(ret == -1, "madvise failed: {}", get_error_msg());
#endif
            batch_size = 0;
        }
        host_page = host_page_end;
    }

    if (batch_size > 0) {
        uint8_t *memory = &state.memory[batch_start];
#ifdef _WIN32
        const BOOL ret = VirtualFree(memory, batch_size, MEM_DECOMMIT);
        LOG_CRITICAL_IF(!ret, "VirtualFree failed: {}", get_error_msg());
#elif defined(__SWITCH__)
        (void)memory;
        switch_decommit_range(state, batch_start, batch_size);
#else
        int ret = mprotect(memory, batch_size, PROT_NONE);
        LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
        ret = madvise(memory, batch_size, MADV_DONTNEED);
        LOG_CRITICAL_IF(ret == -1, "madvise failed: {}", get_error_msg());
#endif
    }
}

uint32_t mem_available(MemState &state) {
    return state.allocator.free_slot_count(0, state.allocator.max_offset) * STANDARD_PAGE_SIZE;
}

const char *mem_name(Address address, MemState &state) {
    if (PAGE_NAME_TRACKING) {
        return state.page_name_map.find(address / STANDARD_PAGE_SIZE)->second.c_str();
    }
    return "";
}

void deinit_mem(MemState &state) {
    const std::lock_guard<std::mutex> gen_lock(state.generation_mutex);

    {
        const std::lock_guard<std::mutex> prot_lock(state.protect_mutex);
        state.protect_tree.clear();
    }

#ifdef __SWITCH2__
    switch_restore_null_page();
#endif
#ifdef __SWITCH__
    if (g_switch_pool_ready) {
        g_switch_pool_cleanup_failed = !switch_decommit_range(state, 0, TOTAL_MEM_SIZE);
        if (g_switch_pool_cleanup_failed)
            LOG_ERROR("Switch page-table per-game cleanup was incomplete; the next in-process launch will be refused");
    }
#endif
    state.memory.reset();
    state.alloc_table.reset();
    state.allocator.reset();
    state.page_name_map.clear();
    state.page_table.reset();
    state.external_mapping.clear();
    state.use_page_table = false;
    state.host_page_size = 0;
}

#ifdef _WIN32

static LONG WINAPI exception_handler(PEXCEPTION_POINTERS pExp) noexcept {
    if (pExp->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && IsDebuggerPresent()) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto ptr = reinterpret_cast<uint8_t *>(pExp->ExceptionRecord->ExceptionInformation[1]);
    const bool is_writing = pExp->ExceptionRecord->ExceptionInformation[0] == 1;
    const bool is_executing = pExp->ExceptionRecord->ExceptionInformation[0] == 8;

    if (pExp->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && !is_executing) {
        if (access_violation_handler(ptr, is_writing)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

static void register_access_violation_handler(const AccessViolationHandler &handler) {
    access_violation_handler = handler;
    if (!AddVectoredExceptionHandler(1, exception_handler)) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
}

#elif defined(__SWITCH__)

static void register_access_violation_handler(const AccessViolationHandler &handler) {
    // Horizon has no POSIX-signal access-violation delivery. Keep the handler
    // (so it can be invoked explicitly) but install nothing — guest memory is
    // committed eagerly at allocation time rather than lazily on fault, and the
    // GPU write-protection sync that relies on faults is disabled.
    access_violation_handler = handler;
}

#else

static void signal_handler(int sig, siginfo_t *info, void *uct) noexcept {
    auto context = static_cast<ucontext_t *>(uct);

#ifdef __aarch64__
#ifdef __APPLE__
    const uint32_t esr = context->uc_mcontext->__es.__esr;
#else
    _aarch64_ctx *ctx = reinterpret_cast<_aarch64_ctx *>(context->uc_mcontext.__reserved);
    // get the ESR register
    while (ctx->magic != ESR_MAGIC) {
        if (ctx->magic == 0)
            [[unlikely]]
            raise(SIGTRAP);
        else
            [[likely]]
            ctx = reinterpret_cast<_aarch64_ctx *>(reinterpret_cast<uint8_t *>(ctx) + ctx->size);
    }

    const uint64_t esr = reinterpret_cast<esr_context *>(ctx)->esr;
#endif
    // https://developer.arm.com/documentation/ddi0595/2021-03/AArch64-Registers/ESR-EL1--Exception-Syndrome-Register--EL1-
    const uint32_t exception_class = static_cast<uint32_t>(esr) >> 26;
    const bool is_executing = (exception_class == 0b100000) || (exception_class == 0b100001);
    const bool is_data_abort = (exception_class == 0b100100) || (exception_class == 0b100101);
    const bool is_writing = is_data_abort && (esr & (1 << 6));
#else
#ifdef __APPLE__
    const uint64_t err = context->uc_mcontext->__es.__err;
#else
    const uint64_t err = context->uc_mcontext.gregs[REG_ERR];
#endif
    const bool is_executing = err & 0x10;
    const bool is_writing = err & 0x2;
#endif

    if (!is_executing) {
        if (access_violation_handler(reinterpret_cast<uint8_t *>(info->si_addr), is_writing)) {
            return;
        }
    }

    LOG_CRITICAL("Unhandled access to 0x{:X}", reinterpret_cast<uintptr_t>(info->si_addr));
    raise(SIGTRAP);
    return;
}

static void register_access_violation_handler(const AccessViolationHandler &handler) {
    access_violation_handler = handler;
    struct sigaction sa;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = signal_handler;
    if (sigaction(SIGSEGV, &sa, nullptr) == -1) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
#ifdef __APPLE__
    // When accessing memory region which is PROT_NONE on macOS, it is raising SIGBUS not SIGSEGV.
    // So apply same signal handler to SIGBUS
    if (sigaction(SIGBUS, &sa, nullptr) == -1) {
        LOG_CRITICAL("Failed to register an exception handler to SIGBUS");
    }
#endif
}

#endif
