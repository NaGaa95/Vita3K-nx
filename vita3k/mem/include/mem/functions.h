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

#pragma once

#include <mem/block.h>
#include <mem/util.h>

#include <functional>

struct MemState;

using AccessViolationHandler = std::function<bool(uint8_t *addr, bool write)>;

// Vita native memory bases. On Switch these high guest addresses are handled by
// the page table (each guest page maps to an arbitrary low host page), so no
// relocation is needed.
#ifdef VITA3K_IDENTITY_MEMORY
// Guest addresses are host addresses, and only 0x80000000-0xBFFFFFFF is free
// for them (mem.cpp): main memory first, then physically contiguous memory and
// CDRAM in the upper quarters. Games ask the kernel for these blocks, so where
// they land is the emulator's choice.
constexpr Address cdram_memory_start = 0xB0000000U;
constexpr Address phycont_memory_start = 0xA0000000U;
#else
constexpr Address cdram_memory_start = 0x60000000U;
constexpr Address phycont_memory_start = 0x70000000U;
#endif
constexpr Address user_main_memory_start = 0x80000000U;
// The size of a guest page
constexpr uint32_t STANDARD_PAGE_SIZE = KiB(4);

// Permission when protecting a memory range
// Note: WriteOnly is actually not supported (ReadWrite used instead)
enum struct MemPerm {
    None = 0,
    ReadOnly = 1 << 0,
    WriteOnly = 1 << 1,
    ReadWrite = ReadOnly | WriteOnly
};

constexpr MemPerm most_restrictive_perm(MemPerm a, MemPerm b) {
    if (a == MemPerm::None || b == MemPerm::None)
        return MemPerm::None;
    if (a == MemPerm::ReadOnly || b == MemPerm::ReadOnly)
        return MemPerm::ReadOnly;
    if (a == MemPerm::WriteOnly || b == MemPerm::WriteOnly)
        return MemPerm::WriteOnly;
    return MemPerm::ReadWrite;
}

#ifdef __SWITCH__
// Reserve the guest address space in the Horizon Stack region up front, before
// the renderer and other threads fragment that region. Safe to call more than
// once; the first successful call wins. Returns false if no contiguous slice is
// available. init() falls back to reserving lazily if this was not called.
bool switch_reserve_guest_region();
// Release the established page-table backing pool. Returns false if a live
// alias could not be removed; in that case the backing is deliberately retained
// for a safe retry.
bool switch_release_page_table_region();
// Convert a host pointer (into the guest pool) back to its guest address, honoring
// the non-linear page-table mapping. Used by Ptr(T*, mem). Returns 0 if unmapped.
Address switch_host_to_guest(const MemState &state, const void *host);
// Free the guest reservation + backing pool without an EmuEnvState teardown. Used
// by the --install path before it chainloads the launcher, so hbloader has a clean
// address space (otherwise the leaked reservation fails its next-NRO load).
void switch_release_guest_region();
#endif

#ifdef VITA3K_IDENTITY_MEMORY
// Guest code runs where it is (identity mapping, native execution): loaded code
// pages are made executable (read-only), with the caches made coherent.
bool set_guest_code_executable(const MemState &state, Address addr, uint32_t size);
// Writes into guest memory that may be executable code: an executable page is
// made writable for the write and executable again after it.
bool write_guest_code(const MemState &state, Address addr, const void *data, uint32_t size);
#endif

bool init(MemState &state, const bool use_page_table);
void deinit_mem(MemState &state);
Address alloc(MemState &state, uint32_t size, const char *name, Address start_addr = user_main_memory_start);
Address alloc_aligned(MemState &state, uint32_t size, const char *name, unsigned int alignment, Address start_addr = user_main_memory_start);
void protect_inner(MemState &state, Address addr, uint32_t size, const MemPerm perm);
void unprotect_inner(MemState &state, Address addr, uint32_t size);
bool add_protect(MemState &state, Address addr, const uint32_t size, const MemPerm perm,
    const ProtectCallback &callback, uint64_t *out_id = nullptr);
void remove_protect(MemState &state, Address addr, uint64_t id);
void open_access_parent_protect_segment(MemState &state, Address addr);
void close_access_parent_protect_segment(MemState &state, Address addr);
void add_external_mapping(MemState &mem, Address addr, uint32_t size, uint8_t *addr_ptr);
#ifdef __SWITCH__
bool add_page_alias(MemState &mem, Address dst, Address src, uint32_t size);
#endif
void remove_external_mapping(MemState &mem, uint8_t *addr_ptr, uint32_t size);
bool is_protecting(MemState &state, Address addr, MemPerm *perm = nullptr);
bool is_valid_addr(const MemState &state, Address addr);
bool is_valid_addr_range(const MemState &state, Address start, Address end);
bool is_valid_addr_range_size(const MemState &state, Address start, uint64_t size);
bool is_valid_addr_len(const MemState &state, Address addr, uint32_t len);
// The bytes from addr, at most size, that are one run of host memory, so one host pointer covers them
uint32_t host_run_len(const MemState &state, Address addr, uint32_t size);
// Copies size guest bytes to dst, false and nothing copied when any of them isn't mapped
bool copy_from_guest(const MemState &state, void *dst, Address src, uint32_t size);
// Copies size bytes to the guest up to the first unmapped page, false when it stops there
bool copy_to_guest(const MemState &state, Address dst, const void *src, uint32_t size);
// Copies a guest string up to its terminator or max bytes like sceKernelStrncpyFromUser.
// Gives the length of the copy, max when no terminator is in it, -1 at an unmapped page.
int strncpy_from_guest(const MemState &state, char *dst, Address src, uint32_t max);
bool handle_access_violation(MemState &state, uint8_t *addr, bool write) noexcept;
// Before the kernel writes guest memory for Vita3K (a file read or socket
// receive straight into it): a write-protected page there would make that
// call fail rather than fault, so the range is made writable first, as a
// write fault would (the textures there are marked dirty).
void prepare_guest_write(MemState &state, Address addr, uint32_t size);
#ifdef VITA3K_IDENTITY_MEMORY
// From the exception handler: a write fault at this address. True when it was
// a write-protected guest page, now writable again, and the write can be
// retried.
bool identity_handle_write_fault(uint32_t address);
// From the exception handler: guest code ran from a page that is not code
// (code made while the program runs). True when the page is code now.
bool identity_handle_exec_fault(uint32_t address);
// From the exception handler: an access to an unmapped guest page. True when
// it was only being remapped (made code) and the access can be retried.
bool identity_handle_unmapped_fault(uint32_t address);
#endif
Block alloc_block(MemState &mem, uint32_t size, const char *name, Address start_addr = user_main_memory_start);
// Allocates size bytes at address, or returns 0 when any of their pages is taken
Address try_alloc_at(MemState &state, Address address, uint32_t size, const char *name);
// The lowest address in the range_size bytes from base of size free bytes that is a multiple of
// alignment, a power of two, and of a page, or 0
Address find_free(const MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment);
// Allocates size bytes at the address find_free gives, or returns 0
Address alloc_first_fit(MemState &state, Address base, uint32_t range_size, uint32_t size, uint32_t alignment, const char *name);
void free(MemState &state, Address address);
uint32_t mem_available(MemState &state);
const char *mem_name(Address address, MemState &state);
