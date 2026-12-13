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

#include <mem/util.h>

#include <deko3d.h>

#include <array>
#include <memory>

struct MemState;
// libnx's (the Switch 2's deko3d does not declare it)
struct NvAddressSpace;

namespace renderer::deko3d {

// The copy of guest memory that the GPU reads vertices and indices from (32-bit build). The system refuses to
// write-protect pages that the GPU can access, and the textures are protected to see when they change. The same
// protection tells which pages have to be copied again.
class GuestMirror {
public:
    GuestMirror();
    ~GuestMirror();

    // false when there are no addresses for it
    bool init(DkDevice device);
    void destroy();

    // Where the GPU finds the range, 0 when there is no memory for it. Only current after update.
    DkGpuAddr find(Address address, uint32_t size);
    // nothing was written to the pages of the range since they were copied
    bool is_current(Address address, uint32_t size) const;
    // true if any page in the range is rewritten frequently (promoting pages at HOT_WRITES)
    bool is_hot(Address address, uint32_t size);
    // copies what was written since the last time
    void update(MemState &mem, Address address, uint32_t size);
    // The GPU is about to write to the range, after update. What it writes stays when the CPU writes next to it.
    void keep_gpu_writes(Address address, uint32_t size);
    // the range can be used for something else, once the GPU is done with it
    void forget(Address address, uint32_t size);

private:
    static constexpr Address BASE = 0x80000000U;
    static constexpr uint32_t SIZE = 0x40000000U;
    // Only the parts of guest memory that are read get a copy, in windows of this size.
    static constexpr uint32_t WINDOW_SIZE = 2 * 1024 * 1024;
    static constexpr uint32_t PAGE_SIZE = 4096;
    static constexpr uint32_t PAGE_COUNT = WINDOW_SIZE / PAGE_SIZE;

    struct Window;

    NvAddressSpace *address_space = nullptr;
    // of the GPU, for all of guest memory
    DkGpuAddr addresses = 0;
    std::array<std::unique_ptr<Window>, SIZE / WINDOW_SIZE> windows;
    std::array<bool, SIZE / WINDOW_SIZE> no_memory{};

    static bool contains(Address address, uint32_t size) {
        return size != 0 && address >= BASE && size <= SIZE && address - BASE <= SIZE - size;
    }
    bool create_window(uint32_t index);
    void destroy_window(uint32_t index);
    static void update_window(MemState &mem, Window &window, Address begin, Address end);
    static void copy(Window &window, Address begin, Address end);
};

} // namespace renderer::deko3d
