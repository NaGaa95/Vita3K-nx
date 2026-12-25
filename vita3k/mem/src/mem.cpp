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
#include <atomic>
#include <bit>
#include <cassert>
#include <cstring>
#include <mutex>
#include <new>
#include <string_view>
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
static bool identity_commit(uint64_t start, uint64_t size, std::string_view name) {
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
static bool handle_access_violation(MemState &state, uint8_t *addr, bool write) noexcept;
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

// Entry for a guest page that isn't mapped to the guest. Must be null: Dynarmic only diverts
// to the checked memory callbacks on a zero entry, and the desktop "identity" entry
// (memory.get() + addr, which faults inside its 4 GiB PROT_NONE reservation) lands
// outside the far smaller Switch pool for any high guest address.
static constexpr PagePtr SWITCH_UNBACKED_PAGE = nullptr;

static bool switch_pool_init(size_t pool_bytes, uint32_t total_pages) {
    if (g_switch_pool_ready)
        return true;
#ifdef __SWITCH2__
    constexpr size_t ALIGN = GUEST_PAGE_SIZE;
#else
    // As the addresses it is mapped to, so that the kernel can map it with large pages
    constexpr size_t ALIGN = 0x200000; // 2 MiB
#endif
    g_switch_pool = static_cast<uint8_t *>(memalign(ALIGN, pool_bytes));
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

constexpr uint64_t TOTAL_MEM_SIZE = GiB(4);
#ifdef NDEBUG
constexpr bool PAGE_NAME_TRACKING = false;
#else
constexpr bool PAGE_NAME_TRACKING = true;
#endif

// The memory whose faults the handler takes, the one of the last init
static std::atomic<MemState *> fault_state = nullptr;
#ifndef __SWITCH__
static void install_fault_handler();
#endif

static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, std::string_view name);
static void set_guest_perm(MemState &state, uint32_t start_page, uint32_t page_count, MemPerm perm);
#ifndef __SWITCH__
static void close_host_pages(MemState &state, Address address, uint32_t size);
#endif
static void protect_inner(MemState &state, Address addr, uint32_t size, MemPerm perm);
static void unprotect_inner(MemState &state, Address addr, uint32_t size);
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
    if (!switch_pool_init(want, static_cast<uint32_t>(TOTAL_MEM_SIZE / GUEST_PAGE_SIZE)))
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
    if (switch_pool_init(want, static_cast<uint32_t>(TOTAL_MEM_SIZE / GUEST_PAGE_SIZE))) {
        if (spans_chunks) {
            const std::lock_guard<std::mutex> lock(g_switch_pool_mutex);
            u64 free_from = base;
            const auto block_until = [&](const u64 end) {
                for (; free_from < end; free_from += GUEST_PAGE_SIZE)
                    switch_pool_block_slot(static_cast<uint32_t>((free_from - base) / GUEST_PAGE_SIZE));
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
#ifndef __SWITCH2__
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

// Back npages free guest pages from gp0 on with low host pages from the pool.
// The guest address (which may be far above the mappable Stack region, e.g.
// 0x81000000) is thereby decoupled from the low host address svcMapMemory requires.
static bool switch_commit_range(MemState &state, uint32_t gp0, uint32_t npages, std::string_view name) {
    const std::lock_guard<std::mutex> lock(g_switch_pool_mutex);
    const auto first = g_switch_guest_pool.begin() + gp0;
    if (const auto stale = std::count_if(first, first + npages, [](int32_t pp) { return pp >= 0; })) {
        // A free allocator range must never retain page-table backing. Mixing
        // old slots with a new contiguous pool run breaks the host-contiguity
        // guarantee used by bulk memcpy/memset and can expose stale title RAM.
        LOG_CRITICAL("Guest allocation '{}' at 0x{:X} overlaps {} stale mapped page(s)",
            name, gp0 * GUEST_PAGE_SIZE, stale);
        return false;
    }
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
    run = switch_pool_alloc_run(npages);
    mapped = run != UINT32_MAX;
#else
    for (int attempt = 0; attempt < 128 && !mapped; attempt++) {
        run = switch_pool_alloc_run(npages);
        if (run == UINT32_MAX)
            break; // no contiguous run of `npages` pages left
        uint8_t *const try_host = state.memory.get() + static_cast<size_t>(run) * GUEST_PAGE_SIZE;
        void *const try_src = g_switch_pool + static_cast<size_t>(run) * GUEST_PAGE_SIZE;
        const Result ret = svcMapMemory(try_host, try_src, static_cast<size_t>(npages) * GUEST_PAGE_SIZE);
        if (R_SUCCEEDED(ret)) {
            mapped = true;
            break;
        }
        switch_pool_free_run(run, npages);
        // Walk the destination; block every slot that is not Unmapped (type 0)
        // so the next attempt routes around the stray kernel mapping.
        const u64 dst_begin = reinterpret_cast<u64>(try_host);
        const u64 dst_end = dst_begin + static_cast<u64>(npages) * GUEST_PAGE_SIZE;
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
                for (; b < be; b += GUEST_PAGE_SIZE) {
                    switch_pool_block_slot(static_cast<uint32_t>((b - res_base) / GUEST_PAGE_SIZE));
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
                static_cast<void *>(try_host), npages, ret);
            break;
        }
    }
#endif
    if (!mapped) {
        LOG_CRITICAL("Guest pool: could not map {} pages for guest 0x{:X} (free {} pages) after blocking {} stray reservation slot(s)",
            npages, gp0 * GUEST_PAGE_SIZE, g_switch_pool_free_pages, total_blocked);
        spdlog::default_logger()->flush();
        return false;
    }
    if (total_blocked > 0)
        LOG_INFO("Guest pool: routed a {}-page alloc around {} stray reservation slot(s)", npages, total_blocked);
    uint8_t *const run_host = state.memory.get() + static_cast<size_t>(run) * GUEST_PAGE_SIZE;
    std::memset(run_host, 0, static_cast<size_t>(npages) * GUEST_PAGE_SIZE);
    for (uint32_t i = 0; i < npages; i++) {
        g_switch_guest_pool[gp0 + i] = static_cast<int32_t>(run + i);
        g_switch_pool_guest[run + i] = static_cast<int32_t>(gp0 + i); // reverse: host->guest
    }
    return true;
}

// Point the page table entries of guest pages at their backing, or at nothing while the guest has no
// access. An entry that points at an external mapping stays.
static void switch_map_pages(MemState &state, uint32_t gp0, uint32_t npages, bool mapped) {
    const std::lock_guard<std::mutex> lock(g_switch_pool_mutex);
    for (uint32_t gp = gp0; gp < gp0 + npages; gp++) {
        const int32_t pp = g_switch_guest_pool[gp];
        if (!mapped)
            state.page_table[gp] = SWITCH_UNBACKED_PAGE;
        else if (pp >= 0 && !state.page_table[gp])
            // page_table[gp] + guest_addr == host page (see Ptr::get).
            state.page_table[gp] = (state.memory.get() + static_cast<size_t>(pp) * GUEST_PAGE_SIZE) - static_cast<size_t>(gp) * GUEST_PAGE_SIZE;
    }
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

    // A host page holds whole guest pages
    assert(state.host_page_size >= GUEST_PAGE_SIZE);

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

    const size_t table_length = TOTAL_MEM_SIZE / GUEST_PAGE_SIZE;
    state.alloc_table = AllocPageTable(new AllocMemPage[table_length]);
    memset(state.alloc_table.get(), 0, sizeof(AllocMemPage) * table_length);

    state.allocator.set_maximum(table_length);
    state.pages = std::make_unique<std::atomic<uint8_t>[]>(table_length);

    fault_state = &state;
#ifndef __SWITCH__
    // Once per process, so the JIT's handler, which comes later and hands on what isn't its own, stays
    // in front of it for every app
    static std::once_flag fault_handler_installed;
    std::call_once(fault_handler_installed, install_fault_handler);
#endif

#ifdef VITA3K_IDENTITY_MEMORY
    // Only the window can hold guest memory: everything outside it (but the
    // null page, allocated below) is marked used for good.
    state.allocator.allocate_at(1, static_cast<uint32_t>(IDENTITY_BASE / GUEST_PAGE_SIZE) - 1);
    state.allocator.allocate_at(static_cast<uint32_t>(IDENTITY_END / GUEST_PAGE_SIZE),
        static_cast<uint32_t>(table_length - IDENTITY_END / GUEST_PAGE_SIZE));
#endif

    // The null pages are an allocation that is never mapped to the guest, so every access to them
    // faults
    const Address null_address = alloc_inner(state, 0, state.host_page_size / GUEST_PAGE_SIZE, "null");
    assert(null_address == 0);
#ifdef __SWITCH__
    if (g_switch_commit_failed) {
        LOG_CRITICAL("Guest memory backing is unavailable, cannot launch");
        return false;
    }
#endif

#ifdef VITA3K_IDENTITY_MEMORY
    state.use_page_table = false;
#elif defined(__SWITCH__)
    // Switch guest memory is backed by a non-linear low-memory pool, so the CPU
    // always uses Dynarmic's established page-table path.
    state.use_page_table = true;
    state.page_table = PageTable(new PagePtr[table_length]);
    std::fill_n(state.page_table.get(), table_length, SWITCH_UNBACKED_PAGE);
#else
    state.use_page_table = use_page_table;
    if (use_page_table) {
        state.page_table = PageTable(new PagePtr[TOTAL_MEM_SIZE / GUEST_PAGE_SIZE]);
        // we use an absolute offset (it is faster), so each entry is the same
        std::fill_n(state.page_table.get(), TOTAL_MEM_SIZE / GUEST_PAGE_SIZE, state.memory.get());
    }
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

// Whether the guest may do access with every page from start_page to end_page
static bool guest_may(const MemState &state, uint32_t start_page, uint32_t end_page, MemPerm access) {
    const auto needed = static_cast<uint8_t>(access);
    uint32_t page = start_page;
    // Eight pages at a time, since draws check their whole vertex buffers
    static_assert(sizeof(std::atomic<uint8_t>) == sizeof(uint8_t));
    const uint64_t needed_of_all = needed * UINT64_C(0x0101010101010101);
    for (; page + sizeof(uint64_t) <= end_page; page += sizeof(uint64_t)) {
        uint64_t bits;
        std::memcpy(&bits, reinterpret_cast<const uint8_t *>(state.pages.get()) + page, sizeof(bits));
        if ((bits & needed_of_all) != needed_of_all)
            return false;
    }
    for (; page < end_page; page++) {
        if ((state.pages[page].load(std::memory_order_relaxed) & needed) != needed)
            return false;
    }
    return true;
}

// Sets what the guest may do with page_count pages from start_page on
static void set_guest_perm(MemState &state, uint32_t start_page, uint32_t page_count, MemPerm perm) {
    for (uint32_t page = start_page; page < start_page + page_count; page++) {
        state.pages[page].store((state.pages[page].load() & ~PAGE_PERM_MASK) | static_cast<uint8_t>(perm));
    }
}

bool is_valid_addr(const MemState &state, Address addr) {
    const uint32_t page_num = addr / GUEST_PAGE_SIZE;
    return addr && guest_may(state, page_num, page_num + 1, MemPerm::ReadOnly);
}

// Whether the guest may do access with all of the len bytes at addr
static bool guest_may_len(const MemState &state, Address addr, uint32_t len, MemPerm access) {
    // An empty range reads nothing
    if (len == 0)
        return true;
    // The null pages are reserved, not guest memory
    if (addr < state.host_page_size)
        return false;
    const uint64_t end = static_cast<uint64_t>(addr) + len;
    if (end > (UINT64_C(1) << 32))
        return false;
    const uint32_t start_page = addr / GUEST_PAGE_SIZE;
    const uint32_t end_page = static_cast<uint32_t>((end + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE);
    return guest_may(state, start_page, end_page, access);
}

bool is_valid_addr_len(const MemState &state, Address addr, uint32_t len) {
    return guest_may_len(state, addr, len, MemPerm::ReadOnly);
}

bool is_valid_addr_range_size(const MemState &state, Address start, uint64_t size) {
    return size <= UINT32_MAX && is_valid_addr_len(state, start, static_cast<uint32_t>(size));
}

bool is_writable_addr_len(const MemState &state, Address addr, uint32_t len) {
    return guest_may_len(state, addr, len, MemPerm::ReadWrite);
}

// The bytes from addr to the end of its page, at most left
static uint32_t page_chunk(Address addr, uint32_t left) {
    return std::min(left, GUEST_PAGE_SIZE - addr % GUEST_PAGE_SIZE);
}

uint32_t host_run_len(const MemState &state, Address addr, uint32_t size) {
    if (!state.use_page_table)
        return size;
    // Pages with the same table entry are one run of host memory
    const uint32_t first_page = addr / GUEST_PAGE_SIZE;
    uint32_t len = page_chunk(addr, size);
    for (uint32_t page = first_page + 1; len < size && page < TOTAL_MEM_SIZE / GUEST_PAGE_SIZE && state.page_table[page] == state.page_table[first_page]; page++)
        len += std::min(size - len, GUEST_PAGE_SIZE);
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
        if (!is_writable_addr_len(state, addr, count))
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
        // The terminator is looked for in the copy, so another thread writing the string meanwhile can't
        // leave the copy without one
        std::memcpy(dst + copied, Ptr<const char>(addr).get(state), count);
        if (const void *const end = std::memchr(dst + copied, '\0', count))
            return static_cast<int>(static_cast<const char *>(end) - dst);
        copied += count;
    }
    return static_cast<int>(max);
}

// Takes page_count pages from start_page on, which must be free, filled with zeros and not mapped
// to the guest
static Address alloc_inner(MemState &state, uint32_t start_page, uint32_t page_count, std::string_view name) {
    // No pages, from a size of 0 or one that wrapped when rounded up to pages, would reserve nothing
    if (page_count == 0)
        return 0;
    if (state.allocator.allocate_at(start_page, page_count) < 0)
        return 0;
    const uint32_t page_num = start_page;

    const uint32_t size = page_count * GUEST_PAGE_SIZE;
    const Address addr = page_num * GUEST_PAGE_SIZE;

    const Address commit_start = align_down(addr, state.host_page_size);
    const Address commit_end = align(addr + size, state.host_page_size);
    const uint32_t commit_size = commit_end - commit_start;

#ifdef VITA3K_IDENTITY_MEMORY
    // The null page is the one allocation outside the window; it stays unbacked.
    if (identity_in_window(commit_start, commit_size)) {
        const uint64_t commit_limit = static_cast<uint64_t>(commit_start) + commit_size;
        if (!identity_commit(commit_start, commit_size, name) || !identity_make_writable(commit_start, commit_limit)) {
            state.allocator.free(page_num, page_count);
            g_switch_commit_failed = true;
            return 0;
        }
        // A page a protection still covers is read only. Its fault would wait for the lock held here.
        identity_set_data_permission(commit_start, commit_limit, Perm_Rw);
        std::memset(reinterpret_cast<void *>(static_cast<uintptr_t>(addr)), 0, size);
    }
#elif defined(__SWITCH__)
    // Until they are mapped to the guest their page table entries stay null
    if (!switch_commit_range(state, commit_start / GUEST_PAGE_SIZE, commit_size / GUEST_PAGE_SIZE, name)) {
        state.allocator.free(page_num, page_count);
        g_switch_commit_failed = true;
        return 0;
    }
#else
    uint8_t *const commit_ptr = &state.memory[commit_start];

    // Make memory chunk available to access
#ifdef _WIN32
    const void *const ret = VirtualAlloc(commit_ptr, commit_size, MEM_COMMIT, PAGE_READWRITE);
    LOG_CRITICAL_IF(!ret, "VirtualAlloc failed: {}", get_error_msg());
#else
    const int ret = mprotect(commit_ptr, commit_size, PROT_READ | PROT_WRITE);
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
#endif
    std::memset(&state.memory[addr], 0, size);
    // Until they are mapped to the guest the CPU faults on them
    close_host_pages(state, addr, size);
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
        const uint32_t total_allocated = (state.allocator.max_offset - state.allocator.free_slot_count(0, state.allocator.max_offset)) * GUEST_PAGE_SIZE;
        TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);
        TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_allocated));
    }
#endif

    return addr;
}

static void align_to_page(Address &addr, uint32_t &size) {
    const Address end = align(addr + size, GUEST_PAGE_SIZE);
    addr = align_down(addr, GUEST_PAGE_SIZE);
    size = end - addr;
}

// Notes whether a protection holds the host pages of the size bytes at addr
static void note_protected_pages(MemState &state, Address addr, uint32_t size, bool is_protected) {
    if (size == 0)
        return;
    const uint32_t first = align_down(addr, state.host_page_size) / GUEST_PAGE_SIZE;
    const auto end = static_cast<uint32_t>((static_cast<uint64_t>(align_down(addr + size - 1, state.host_page_size)) + state.host_page_size) / GUEST_PAGE_SIZE);
    for (uint32_t page = first; page < end; page++) {
        const uint8_t bits = state.pages[page].load();
        state.pages[page].store(is_protected ? (bits | PAGE_PROTECTED) : (bits & ~PAGE_PROTECTED));
    }
}

#ifdef __SWITCH__
// Sets the access the host has to the pages of the size bytes at addr
static bool set_host_access(MemState &, Address addr, uint32_t size, MemPerm perm) {
#ifdef VITA3K_IDENTITY_MEMORY
    // Only write protection is real (write tracking above); a protection without any access stays advisory
    if (perm != MemPerm::None)
        identity_protect(addr, size, perm);
#else
    // Horizon has no resumable access-violation handler. Guest backing remains
    // writable and protection is advisory on this platform.
    (void)addr;
    (void)size;
    (void)perm;
#endif
    return true;
}
#else
// Sets the access the host has to the host pages at start
static bool set_host_access(uint8_t *start, size_t size, MemPerm perm) {
#ifdef _WIN32
    DWORD old_protect = 0;
    const BOOL ret = VirtualProtect(start, size, (perm == MemPerm::None) ? PAGE_NOACCESS : ((perm == MemPerm::ReadOnly) ? PAGE_READONLY : PAGE_READWRITE), &old_protect);
    LOG_CRITICAL_IF(!ret, "VirtualProtect failed: {}", get_error_msg());
    return ret;
#else
    const int ret = mprotect(start, size, (perm == MemPerm::None) ? PROT_NONE : ((perm == MemPerm::ReadOnly) ? PROT_READ : (PROT_READ | PROT_WRITE)));
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
    return ret != -1;
#endif
}

// Whether the host page at the guest address holds no page mapped to the guest, only free ones and
// ones unmapped from it
static bool is_closed_host_page(const MemState &state, uint64_t address) {
    // Not all in the guest's address space
    if (address > (UINT64_C(1) << 32) - state.host_page_size)
        return false;
    const auto first = static_cast<uint32_t>(address / GUEST_PAGE_SIZE);
    for (uint32_t page = first; page < first + state.host_page_size / GUEST_PAGE_SIZE; page++) {
        if (state.pages[page].load() & PAGE_PERM_MASK)
            return false;
    }
    return true;
}

// The base of the host memory behind the guest address, which an external mapping places anywhere
static uint8_t *host_base(const MemState &state, Address addr) {
    return state.use_page_table ? state.page_table[addr / GUEST_PAGE_SIZE] : state.memory.get();
}

// Sets the access the host has to the host pages that hold the size bytes at addr of the memory at
// base. A host page with no page mapped to the guest is left alone, so it stays with no access all along.
static bool set_host_access(MemState &state, uint8_t *base, Address addr, uint32_t size, MemPerm perm) {
    uint8_t *const target = &base[addr];
    const auto begin = reinterpret_cast<uint8_t *>(align_down(reinterpret_cast<uintptr_t>(target), state.host_page_size));
    const auto end = reinterpret_cast<uint8_t *>(align(reinterpret_cast<uintptr_t>(target + size), state.host_page_size));
    const size_t host_page = state.host_page_size;
    bool ok = true;
    // One call for each run of host pages between the ones left alone
    for (uint8_t *page = begin; page < end; page += host_page) {
        if (is_closed_host_page(state, page - base))
            continue;
        uint8_t *const run_start = page;
        while (page + host_page < end && !is_closed_host_page(state, page + host_page - base))
            page += host_page;
        ok &= set_host_access(run_start, page + host_page - run_start, perm);
    }
    return ok;
}

static bool set_host_access(MemState &state, Address addr, uint32_t size, MemPerm perm) {
    return set_host_access(state, host_base(state, addr), addr, size, perm);
}
#endif

static void unprotect_inner(MemState &state, Address addr, uint32_t size) {
    if (set_host_access(state, addr, size, MemPerm::ReadWrite))
        note_protected_pages(state, addr, size, false);
}

static void protect_inner(MemState &state, Address addr, uint32_t size, const MemPerm perm) {
    note_protected_pages(state, addr, size, true);
    set_host_access(state, addr, size, perm);
}

// Ends the protection at it the way an access to vaddr that faults does. Returns it for run_resolves.
static ProtectSegmentTrees::node_type end_protection(MemState &state, ProtectSegmentTrees::iterator it, Address vaddr, bool write) {
    for (auto &[block_addr, block] : it->second.blocks)
        block.callback(vaddr, write);

    unprotect_inner(state, it->first, it->second.size);
    return state.protect_tree.extract(it);
}

// Runs the resolve callbacks of a protection that ended. Call it with no lock held.
static void run_resolves(const ProtectSegmentTrees::node_type &ended, Address vaddr, bool write) {
    for (const auto &[block_addr, block] : ended.mapped().blocks) {
        if (block.resolve)
            block.resolve(vaddr, write);
    }
}

// Takes the fault of an access to the host address addr. Returns whether the access can go again.
static bool handle_access_violation(MemState &state, uint8_t *addr, bool write) noexcept {
    const uintptr_t memory_addr = reinterpret_cast<uintptr_t>(state.memory.get());
    const uintptr_t fault_addr = reinterpret_cast<uintptr_t>(addr);

    Address vaddr = 0;
    std::unique_lock<std::mutex> lock(state.mutex);
#ifdef VITA3K_IDENTITY_MEMORY
    // A thread of a game that didn't stop can still fault after deinit_mem
    if (!state.pages)
        return false;
#endif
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

    // The guest has no memory there, so the fault is its own
    if (!is_valid_addr(state, vaddr))
        return false;

    // Another thread's fault gave the page back already
    if (!(state.pages[vaddr / GUEST_PAGE_SIZE].load() & PAGE_PROTECTED))
        return true;

    const auto it = state.protect_tree.lower_bound(vaddr);
    if (it == state.protect_tree.end() || vaddr >= it->first + it->second.size) {
        // Protected with no segment, like the memory behind an external mapping
        unprotect_inner(state, align_down(vaddr, state.host_page_size), state.host_page_size);
        LOG_CRITICAL("Unhandled write protected region was valid. Address=0x{:X}", vaddr);
        return true;
    }

    const ProtectSegmentTrees::node_type ended = end_protection(state, it, vaddr, write);

    // The memory is accessible now, so what the resolve callbacks wait for can write to it
    lock.unlock();
    run_resolves(ended, vaddr, write);

    return true;
}

void notify_write_access(uint8_t *address) noexcept {
    if (MemState *const state = fault_state)
        static_cast<void>(handle_access_violation(*state, address, true));
}

// The first protection an access to the size guest bytes at addr faults on, or the tree's end when it
// faults on none. A load faults only on a protection with no access.
static ProtectSegmentTrees::iterator find_protection(MemState &state, Address addr, uint32_t size, bool write) {
    if (size == 0)
        return state.protect_tree.end();

    // A protection holds whole host pages. The tree goes from the highest protection down.
    const Address begin = align_down(addr, state.host_page_size);
    const uint64_t end = align(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(state.host_page_size));
    auto it = state.protect_tree.lower_bound(static_cast<Address>(end - 1));
    while (it != state.protect_tree.end() && static_cast<uint64_t>(it->first) + it->second.size > begin) {
        if (write || it->second.perm == MemPerm::None)
            return it;
        ++it;
    }
    return state.protect_tree.end();
}

bool read_guest(MemState &state, void *dst, Address src, uint32_t size) {
    while (true) {
        ProtectSegmentTrees::node_type ended;
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            // No memory before a game starts and after it ends
            if (!state.pages)
                return false;
            if (!guest_may_len(state, src, size, MemPerm::ReadOnly))
                return false;
            const auto it = find_protection(state, src, size, false);
            if (it == state.protect_tree.end())
                return copy_from_guest(state, dst, src, size);
            ended = end_protection(state, it, std::max(it->first, src), false);
        }
        run_resolves(ended, std::max(ended.key(), src), false);
    }
}

bool write_guest(MemState &state, Address dst, const void *src, uint32_t size) {
    while (true) {
        ProtectSegmentTrees::node_type ended;
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            // No memory before a game starts and after it ends
            if (!state.pages)
                return false;
            // A host tool also writes what the guest may only read, like a debugger does
            if (!guest_may_len(state, dst, size, MemPerm::ReadOnly))
                return false;
            const auto it = find_protection(state, dst, size, true);
            if (it == state.protect_tree.end()) {
                // Each page can have its own host memory
                for (uint32_t copied = 0; copied < size;) {
                    const uint32_t count = page_chunk(dst + copied, size - copied);
                    std::memcpy(Ptr<uint8_t>(dst + copied).get(state), static_cast<const uint8_t *>(src) + copied, count);
                    copied += count;
                }
                return true;
            }
            ended = end_protection(state, it, std::max(it->first, dst), true);
        }
        run_resolves(ended, std::max(ended.key(), dst), true);
    }
}

// The access left when protections with a and b hold the same pages
static MemPerm most_restrictive_perm(MemPerm a, MemPerm b) {
    if (a == MemPerm::None || b == MemPerm::None)
        return MemPerm::None;
    if (a == MemPerm::ReadOnly || b == MemPerm::ReadOnly)
        return MemPerm::ReadOnly;
    if (a == MemPerm::WriteOnly || b == MemPerm::WriteOnly)
        return MemPerm::WriteOnly;
    return MemPerm::ReadWrite;
}

bool add_protect(MemState &state, Address addr, const uint32_t size, const MemPerm perm, const ProtectCallback &callback, const ProtectResolveCallback &resolve, uint64_t *out_id) {
    if (out_id)
        *out_id = 0;
    // An empty range protects nothing
    if (size == 0)
        return true;
    const std::lock_guard<std::mutex> lock(state.mutex);
    ProtectSegmentInfo protect(size, perm);
    align_to_page(addr, protect.size);

    ProtectBlockInfo block;
    // All the pages it holds, which tell remove_protect the parts it reaches into
    block.size = protect.size;
    block.callback = callback;
    block.resolve = resolve;
    block.id = state.next_protect_id++;
    if (out_id)
        *out_id = block.id;

    protect.blocks.emplace(addr, std::move(block));

    // Every protection it overlaps merges into it. The tree goes from the highest protection down.
    const Address own_last = addr + protect.size - 1;
    Address start = addr;
    Address last = own_last;
    // Pages that have the access already are left alone
    bool covered = false;
    bool perm_changed = false;
    auto it = state.protect_tree.lower_bound(last);
    while (it != state.protect_tree.end() && it->first + (it->second.size - 1) >= addr) {
        const Address other_last = it->first + (it->second.size - 1);
        covered |= it->first <= addr && other_last >= own_last;
        start = std::min(start, it->first);
        last = std::max(last, other_last);
        // The shorter list goes into the longer one
        if (it->second.blocks.size() > protect.blocks.size())
            protect.blocks.swap(it->second.blocks);
        protect.blocks.merge(it->second.blocks); // transfer blocks to the new protect
        protect.perm = most_restrictive_perm(protect.perm, it->second.perm);
        perm_changed |= protect.perm != it->second.perm;
        it = state.protect_tree.erase(it);
    }
    if (perm_changed)
        protect_inner(state, start, last - start + 1, protect.perm);
    else if (!covered)
        protect_inner(state, addr, protect.size, protect.perm);

    protect.size = last - start + 1;
    state.protect_tree.emplace(start, std::move(protect));
    return true;
}

// remove_protect with the lock held
static void remove_protect_inner(MemState &state, Address addr, uint32_t size) {
    if (size == 0)
        return;
    // A protection holds whole host pages, so the range goes out to them
    const Address begin = align_down(addr, state.host_page_size);
    const uint64_t end = align(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(state.host_page_size));

    // The tree goes from the highest protection down
    auto it = state.protect_tree.lower_bound(static_cast<Address>(end - 1));
    while (it != state.protect_tree.end() && static_cast<uint64_t>(it->first) + it->second.size > begin) {
        const Address protect_start = it->first;
        const uint64_t protect_end = static_cast<uint64_t>(protect_start) + it->second.size;
        const ProtectSegmentInfo protect = std::move(it->second);
        it = state.protect_tree.erase(it);

        // Only its part in the range opens, so the parts that stay are protected all along
        const Address open_start = std::max(protect_start, begin);
        unprotect_inner(state, open_start, static_cast<uint32_t>(std::min(protect_end, end) - open_start));
        // The parts of it outside the range stay, each with the blocks that reach into it
        const auto keep = [&](uint64_t part_start, uint64_t part_end) {
            if (part_start >= part_end)
                return;
            ProtectSegmentInfo part(static_cast<uint32_t>(part_end - part_start), protect.perm);
            for (const auto &[block_addr, block] : protect.blocks) {
                // Only what it holds of this part, so one that reaches into both parts isn't whole in each
                const uint64_t block_start = std::max<uint64_t>(block_addr, part_start);
                const uint64_t block_end = std::min(static_cast<uint64_t>(block_addr) + block.size, part_end);
                if (block_start >= block_end)
                    continue;
                ProtectBlockInfo kept = block;
                kept.size = static_cast<uint32_t>(block_end - block_start);
                part.blocks.emplace(static_cast<Address>(block_start), std::move(kept));
            }
            state.protect_tree.emplace(static_cast<Address>(part_start), std::move(part));
        };
        keep(protect_start, begin);
        keep(end, protect_end);
    }
}

void remove_protect(MemState &state, Address addr, uint32_t size) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    remove_protect_inner(state, addr, size);
}

void remove_protect_by_id(MemState &state, Address addr, uint64_t id) {
    if (id == 0)
        return;
    const std::lock_guard<std::mutex> lock(state.mutex);
    addr = align_down(addr, state.host_page_size);
    const auto it = state.protect_tree.lower_bound(addr);
    if (it == state.protect_tree.end() || addr - it->first >= it->second.size)
        return;

    auto &blocks = it->second.blocks;
    const auto [first, last] = blocks.equal_range(addr);
    const auto block = std::find_if(first, last, [id](const auto &entry) { return entry.second.id == id; });
    if (block == last)
        return;
    blocks.erase(block);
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

bool is_protecting(MemState &state, Address addr) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.protect_tree.lower_bound(addr);
    return it != state.protect_tree.end() && addr < it->first + it->second.size;
}

bool is_protecting_reads(MemState &state, Address addr) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.protect_tree.lower_bound(addr);
    return it != state.protect_tree.end() && addr < it->first + it->second.size && it->second.perm == MemPerm::None;
}

std::pair<Address, Address> get_protected_range(MemState &state, Address begin, Address end) {
    begin = align_down(begin, state.host_page_size);
    end = align(end, state.host_page_size);
    const std::lock_guard<std::mutex> lock(state.mutex);
    // The tree goes from the highest protection down
    Address first = begin;
    Address last = end;
    for (auto it = state.protect_tree.lower_bound(end - 1); it != state.protect_tree.end() && it->first + it->second.size > begin; ++it) {
        first = std::min(first, it->first);
        last = std::max(last, it->first + it->second.size);
    }
    return { first, last };
}

#ifdef __SWITCH__
// Point every page of [dst, dst+size) at the host backing of [src, src+size),
// so both guest ranges read and write the same bytes.
bool add_page_alias(MemState &mem, Address dst, Address src, uint32_t size) {
    if (!mem.use_page_table || ((dst | src | size) & (GUEST_PAGE_SIZE - 1)) != 0)
        return false;
    // Checked up front so a failure leaves the destination untouched rather than
    // half-aliased.
    for (uint32_t off = 0; off < size; off += GUEST_PAGE_SIZE) {
        if (!mem.page_table[(src + off) / GUEST_PAGE_SIZE]) {
            LOG_ERROR("add_page_alias: source page 0x{:X} has no host backing", src + off);
            return false;
        }
    }
    for (uint32_t off = 0; off < size; off += GUEST_PAGE_SIZE) {
        const Address s = src + off;
        const Address d = dst + off;
        uint8_t *const host = mem.page_table[s / GUEST_PAGE_SIZE] + s;
        mem.page_table[d / GUEST_PAGE_SIZE] = host - d;
    }
    return true;
}
#endif

void add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr) {
    assert(size % GUEST_PAGE_SIZE == 0);
    if (!mem.use_page_table)
        return;

    uintptr_t addr_value = std::bit_cast<uintptr_t>(addr_ptr);
    uint8_t *page_table_entry = addr_ptr - addr;
#ifdef __SWITCH__
    uint8_t **const entries = &mem.page_table[addr / GUEST_PAGE_SIZE];
    std::vector<uint8_t *> original_entries(entries, entries + size / GUEST_PAGE_SIZE);
    if (host_run_len(mem, addr, size) == size) {
        // One bulk copy is substantially cheaper than thousands of 4 KiB memcpys
        memcpy(addr_ptr, original_entries[0] + addr, size);
        std::fill_n(entries, original_entries.size(), page_table_entry);
    } else {
        for (size_t block = 0; block < original_entries.size(); block++) {
            memcpy(addr_ptr + block * GUEST_PAGE_SIZE, original_entries[block] + addr + block * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE);
            entries[block] = page_table_entry;
        }
    }

    const std::lock_guard<std::mutex> lock(mem.mutex);
    mem.external_mapping[addr_value] = { addr, size, std::move(original_entries) };
#else
    uint8_t *original_address = &mem.memory[addr];
    for (int block = 0; block < size / GUEST_PAGE_SIZE; block++) {
        // this is not thread write safe, but hopefully not other thread is busy copying while this happens
        memcpy(addr_ptr + block * GUEST_PAGE_SIZE, original_address + block * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE);
        mem.page_table[addr / GUEST_PAGE_SIZE + block] = page_table_entry;
    }

    const std::lock_guard<std::mutex> lock(mem.mutex);
    // Close the original memory, only its host pages that are all in the mapping, so the memory next
    // to it stays open on a host with pages over 4 KiB
    const uint64_t closed_start = align(static_cast<uint64_t>(addr), static_cast<uint64_t>(mem.host_page_size));
    const uint64_t closed_end = align_down(static_cast<uint64_t>(addr) + size, static_cast<uint64_t>(mem.host_page_size));
    if (closed_start < closed_end) {
        note_protected_pages(mem, static_cast<Address>(closed_start), static_cast<uint32_t>(closed_end - closed_start), true);
        set_host_access(mem, mem.memory.get(), static_cast<Address>(closed_start), static_cast<uint32_t>(closed_end - closed_start), MemPerm::None);
    }

    mem.external_mapping[addr_value] = { addr, size };
#endif
}

void remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size) {
    uintptr_t addr_value = std::bit_cast<uintptr_t>(addr_ptr);
    MemExternalMapping mapping;
    const std::lock_guard<std::mutex> lock(mem.mutex);
    if (mem.use_page_table) {
        auto it = mem.external_mapping.find(addr_value);
        assert(it != mem.external_mapping.end());

        mapping = std::move(it->second);
        mem.external_mapping.erase(it);
    } else {
        mapping.address = static_cast<Address>(addr_ptr - mem.memory.get());
        mapping.size = size;
    }

    // End the protections on this range. Their parts outside it stay.
    remove_protect_inner(mem, mapping.address, mapping.size);

    if (mem.use_page_table) {
#ifdef __SWITCH__
        uint8_t **const entries = &mem.page_table[mapping.address / GUEST_PAGE_SIZE];
        for (size_t block = 0; block < mapping.original_entries.size();) {
            // The pages with the same entry are one run of the pool
            uint8_t *const original = mapping.original_entries[block];
            size_t end = block + 1;
            while (end < mapping.original_entries.size() && mapping.original_entries[end] == original)
                end++;
            const size_t offset = block * GUEST_PAGE_SIZE;
            memcpy(original + mapping.address + offset, addr_ptr + offset, (end - block) * GUEST_PAGE_SIZE);
            std::fill(entries + block, entries + end, original);
            block = end;
        }
#else
        // Open the original memory, which the pages don't point at yet
        if (set_host_access(mem, mem.memory.get(), mapping.address, mapping.size, MemPerm::ReadWrite))
            note_protected_pages(mem, mapping.address, mapping.size, false);
        // Copy back and reset the page table. Both memories are open now, so the copy takes no fault,
        // and with the lock held read_guest and write_guest don't see the pages half moved.
        for (int block = 0; block < mapping.size / GUEST_PAGE_SIZE; block++) {
            // this is not thread write safe, but hopefully not other thread is busy copying while this happens
            memcpy(&mem.memory[mapping.address] + block * GUEST_PAGE_SIZE, addr_ptr + block * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE);
            mem.page_table[mapping.address / GUEST_PAGE_SIZE + block] = mem.memory.get();
        }
#endif
    }
}

// Allocates size bytes of the user address space at a multiple of alignment, where 0 is any page,
// and maps them to the guest
Address alloc(MemState &state, uint32_t size, std::string_view name, uint32_t alignment) {
    const Address addr = allocate(state, user_main_memory_start, 0 - user_main_memory_start, size, alignment, name);
    if (addr)
        map_to_guest(state, addr, size, MemPerm::ReadWrite);
    return addr;
}

Address allocate_at(MemState &state, Address address, uint32_t size, std::string_view name) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    return allocate_at_locked(state, address, size, name);
}

Address allocate_at_locked(MemState &state, Address address, uint32_t size, std::string_view name) {
    const uint32_t wanted_page = address / GUEST_PAGE_SIZE;
    // Not past the end of the address space
    const uint64_t end = static_cast<uint64_t>(address) + size;
    if (end > (UINT64_C(1) << 32))
        return 0;
    const auto page_count = static_cast<uint32_t>((end + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE - wanted_page);
    const Address addr = alloc_inner(state, wanted_page, page_count, name);
    return addr ? address : 0;
}

std::pair<Address, uint32_t> free_range_locked(const MemState &state, Address base, Address end) {
    const uint32_t end_page = end / GUEST_PAGE_SIZE + (end % GUEST_PAGE_SIZE != 0);
    const auto [first, last] = state.allocator.free_run(base / GUEST_PAGE_SIZE, end_page);
    return { first * GUEST_PAGE_SIZE, (last - first) * GUEST_PAGE_SIZE };
}

// The lowest address in the range_size bytes from base of size free bytes that is a multiple of
// alignment, a power of two, and of a page, or 0
static Address find_free(const MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment) {
    const auto page_count = static_cast<uint32_t>(align(static_cast<uint64_t>(size), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE);
    // Only whole pages inside the range count, and the alignment is at least one page
    const uint64_t first_page = align(static_cast<uint64_t>(base), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE;
    const uint64_t end_page = (static_cast<uint64_t>(base) + range_size) / GUEST_PAGE_SIZE;
    if (page_count == 0 || end_page <= first_page)
        return 0;
    const auto page_align = static_cast<uint32_t>(std::max<uint64_t>(align(static_cast<uint64_t>(alignment), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE, 1));
    const int page_num = state.allocator.find_aligned(static_cast<uint32_t>(first_page), static_cast<uint32_t>(end_page), page_count, page_align);
    return page_num < 0 ? 0 : static_cast<Address>(page_num) * GUEST_PAGE_SIZE;
}

Address allocate(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, std::string_view name) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const Address addr = find_free(state, base, range_size, size, alignment);
    if (!addr)
        return 0;
    return alloc_inner(state, addr / GUEST_PAGE_SIZE, static_cast<uint32_t>(align(static_cast<uint64_t>(size), GUEST_PAGE_SIZE) / GUEST_PAGE_SIZE), name);
}

#ifndef __SWITCH__
// Gives the host memory of size bytes at address back, so an access to it faults
static void decommit(MemState &state, Address address, uint32_t size) {
    uint8_t *memory = &state.memory[address];
#ifdef _WIN32
    const BOOL ret = VirtualFree(memory, size, MEM_DECOMMIT);
    LOG_CRITICAL_IF(!ret, "VirtualFree failed: {}", get_error_msg());
#else
    int ret = mprotect(memory, size, PROT_NONE);
    LOG_CRITICAL_IF(ret == -1, "mprotect failed: {}", get_error_msg());
    ret = madvise(memory, size, MADV_DONTNEED);
    LOG_CRITICAL_IF(ret == -1, "madvise failed: {}", get_error_msg());
#endif
}

// Takes the host access away from the host pages that hold any of the size bytes at address and
// no page mapped to the guest, so the CPU faults on them too. One that also holds a mapped page
// keeps its access.
static void close_host_pages(MemState &state, Address address, uint32_t size) {
    const uint64_t host_page = state.host_page_size;
    const uint64_t end = align(static_cast<uint64_t>(address) + size, host_page);
    for (uint64_t page = align_down(static_cast<uint64_t>(address), host_page); page < end; page += host_page) {
        if (!is_closed_host_page(state, page))
            continue;
        const uint64_t run_start = page;
        while (page + host_page < end && is_closed_host_page(state, page + host_page))
            page += host_page;
        set_host_access(&state.memory[run_start], page + host_page - run_start, MemPerm::None);
    }
}
#endif

// The pages that hold any of the size bytes at address, as the first one and their count
static std::pair<uint32_t, uint32_t> pages_of(Address address, uint32_t size) {
    const uint32_t first = address / GUEST_PAGE_SIZE;
    const auto end = static_cast<uint32_t>((static_cast<uint64_t>(address) + size + GUEST_PAGE_SIZE - 1) / GUEST_PAGE_SIZE);
    return { first, end - first };
}

void map_to_guest(MemState &state, Address address, uint32_t size, MemPerm perm) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    assert(state.allocator.free_slot_count(first, first + count) == 0);
    // The host keeps a page the guest may only read writable, for the HLE code that fills it
    set_guest_perm(state, first, count, perm);
#if defined(__SWITCH__) && !defined(VITA3K_IDENTITY_MEMORY)
    switch_map_pages(state, first, count, true);
#endif
    // Give the host pages that hold them their access back. The ones a protection covers get the
    // protection's access and the rest open, which keeps the ones with only unmapped pages closed.
    // The tree runs from the highest address down, and its segments don't overlap.
    const uint64_t host_page = state.host_page_size;
    const uint64_t begin = align_down(static_cast<uint64_t>(address), host_page);
    uint64_t open_end = align(static_cast<uint64_t>(address) + size, host_page);
    for (auto it = state.protect_tree.lower_bound(static_cast<Address>(open_end - 1)); it != state.protect_tree.end() && it->first + static_cast<uint64_t>(it->second.size) > begin; ++it) {
        const uint64_t protect_end = align(it->first + static_cast<uint64_t>(it->second.size), host_page);
        if (protect_end < open_end)
            unprotect_inner(state, static_cast<Address>(protect_end), static_cast<uint32_t>(open_end - protect_end));
        // Only on the host pages of this range, since the rest of the segment kept its access
        const uint64_t replay_begin = std::max(static_cast<uint64_t>(it->first), begin);
        const uint64_t replay_end = std::min(protect_end, open_end);
        if (replay_begin < replay_end)
            protect_inner(state, static_cast<Address>(replay_begin), static_cast<uint32_t>(replay_end - replay_begin), it->second.perm);
        open_end = std::min(open_end, align_down(static_cast<uint64_t>(it->first), host_page));
    }
    if (begin < open_end)
        unprotect_inner(state, static_cast<Address>(begin), static_cast<uint32_t>(open_end - begin));
}

void unmap_from_guest(MemState &state, Address address, uint32_t size) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto [first, count] = pages_of(address, size);
    assert(state.allocator.free_slot_count(first, first + count) == 0);
    set_guest_perm(state, first, count, MemPerm::None);
#ifndef __SWITCH__
    close_host_pages(state, address, size);
#elif !defined(VITA3K_IDENTITY_MEMORY)
    switch_map_pages(state, first, count, false);
#endif
}

void deallocate(MemState &state, Address address) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    const uint32_t page_num = address / GUEST_PAGE_SIZE;
    assert(page_num >= 0);

    // A free that arrives after deinit_mem (a game closing) has no table to look in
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

    for (uint32_t freed = page_num; freed < page_num + page.size; freed++)
        state.pages[freed].store(0);
#ifdef __SWITCH__
    if (!switch_decommit_range(state, static_cast<uint64_t>(page_num) * GUEST_PAGE_SIZE, static_cast<uint64_t>(page.size) * GUEST_PAGE_SIZE)) {
        // Leave allocator and allocation metadata intact. The live kernel alias
        // cannot safely be handed to another guest allocation.
        LOG_ERROR("Guest allocation at 0x{:X} retained after page-table unmap failure", page_num * GUEST_PAGE_SIZE);
        return;
    }
#endif
    page.allocated = 0;

    state.allocator.free(page_num, page.size);
    if (PAGE_NAME_TRACKING) {
        state.page_name_map.erase(page_num);
    }

#ifdef TRACY_ENABLE
    if (TracyIsConnected) {
        TracyFreeN(reinterpret_cast<void *>(static_cast<uintptr_t>(page_num) * GUEST_PAGE_SIZE), guest_memory_pool_name);
        const uint32_t total_allocated = (state.allocator.max_offset - state.allocator.free_slot_count(0, state.allocator.max_offset)) * GUEST_PAGE_SIZE;
        TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);
        TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_allocated));
    }
#endif

#ifndef __SWITCH__
    assert(!state.use_page_table || state.page_table[address / GUEST_PAGE_SIZE] == state.memory.get());
    const Address region_start = page_num * GUEST_PAGE_SIZE;
    const Address region_end = region_start + page.size * GUEST_PAGE_SIZE;
    // A host page left with no mapped page takes no access from now on
    close_host_pages(state, region_start, region_end - region_start);

    Address host_page = align_down(region_start, state.host_page_size);
    Address batch_start = 0;
    uint32_t batch_size = 0;

    while (host_page < region_end) {
        Address host_page_end = host_page + state.host_page_size;
        uint32_t first_guest = host_page / GUEST_PAGE_SIZE;
        uint32_t last_guest = host_page_end / GUEST_PAGE_SIZE;

        if (state.allocator.free_slot_count(first_guest, last_guest) == (last_guest - first_guest)) {
            if (batch_size == 0)
                batch_start = host_page;
            batch_size += state.host_page_size;
        } else if (batch_size > 0) {
            decommit(state, batch_start, batch_size);
            batch_size = 0;
        }
        host_page = host_page_end;
    }

    if (batch_size > 0)
        decommit(state, batch_start, batch_size);
#endif
}

uint32_t mem_available(MemState &state) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    return state.allocator.free_slot_count(0, state.allocator.max_offset) * GUEST_PAGE_SIZE;
}

bool next_allocation(MemState &state, Address from, MemAllocation &allocation) {
    const std::lock_guard<std::mutex> lock(state.mutex);
    // No memory before a game starts and after it ends
    if (!state.alloc_table)
        return false;
    const auto page_count = static_cast<uint32_t>(TOTAL_MEM_SIZE / GUEST_PAGE_SIZE);
    for (uint32_t page = from / GUEST_PAGE_SIZE + (from % GUEST_PAGE_SIZE != 0); page < page_count; page++) {
        if (!state.alloc_table[page].allocated)
            continue;
        allocation.address = page * GUEST_PAGE_SIZE;
        allocation.size = state.alloc_table[page].size * GUEST_PAGE_SIZE;
        const auto name = state.page_name_map.find(page);
        allocation.name = name == state.page_name_map.end() ? std::string() : name->second;
        return true;
    }
    return false;
}

void deinit_mem(MemState &state) {
    // Only when no later init took the handler
    MemState *served = &state;
    fault_state.compare_exchange_strong(served, nullptr);
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.protect_tree.clear();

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
    state.pages.reset();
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

    MemState *const state = fault_state;
    if (state && pExp->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && !is_executing) {
        if (handle_access_violation(*state, ptr, is_writing)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

static void install_fault_handler() {
    if (!AddVectoredExceptionHandler(1, exception_handler)) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
}

#elif !defined(__SWITCH__)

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

    MemState *const state = fault_state;
    if (state && !is_executing) {
        if (handle_access_violation(*state, reinterpret_cast<uint8_t *>(info->si_addr), is_writing)) {
            return;
        }
    }

    LOG_CRITICAL("Unhandled access to 0x{:X}", reinterpret_cast<uintptr_t>(info->si_addr));
    raise(SIGTRAP);
    return;
}

static void install_fault_handler() {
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
