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

#include <deko3d.h>

#include <bit>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace renderer::deko3d {

// the library aborts when it gets no memory
bool has_memory(uint32_t size);

// The library makes the pages of a block uncached for the CPU unless the block is CPU cached, and
// cached again when it is destroyed. Memory only the GPU uses needs neither: with these flags its
// pages stay as they are, and what the CPU wrote there before has to be flushed once, with
// flush_gpu_only, before the GPU uses the block.
bool is_gpu_only(uint32_t flags);
uint32_t gpu_only_flags(uint32_t flags);
void flush_gpu_only(DkMemBlock block);

// Gives whole pages the GPU used back to the heap. Locks and counters do not work in a page that
// stayed uncached, so one that cannot be made cached again is kept out of the heap.
void free_gpu_pages(void *memory, size_t size);

// The memory of the library (DkDeviceMaker::cbAlloc and cbFree)
DkResult allocate_device_memory(void *user_data, size_t alignment, size_t size, void **memory);
void free_device_memory(void *user_data, void *memory);

struct Block {
    DkMemBlock handle = nullptr;
    uint8_t *cpu = nullptr;
    DkGpuAddr gpu = DK_GPU_ADDR_INVALID;
    uint32_t size = 0;

    // Rounded up to whole pages. With storage, the block is made of these pages, which must outlive it.
    bool create(DkDevice device, uint32_t size, uint32_t flags, void *storage = nullptr);
    void destroy();
    explicit operator bool() const {
        return handle != nullptr;
    }
};

// Memory the GPU reads later, released in the order it was allocated
class Ring {
public:
    const char *name = "ring";
    uint32_t alignment = 4;
    // waits for the oldest submission, false when nothing is pending
    std::function<bool()> make_room;

    // cpu_cached is for what the GPU writes, the reader invalidates the cache first
    bool create(DkDevice device, uint32_t capacity, const char *name, uint32_t alignment, bool cpu_cached = false);
    void destroy();

    // nullptr when it cannot fit. The bytes before, counted back from the allocation, are in the ring too (they are
    // not allocated, only addresses that the GPU can read).
    uint8_t *allocate(uint32_t size, DkGpuAddr &address, uint32_t before = 0);

    uint64_t get_head() const {
        return head;
    }
    uint64_t get_tail() const {
        return tail;
    }
    void release_until(uint64_t position) {
        if (position > tail)
            tail = position;
    }
    uint32_t size() const {
        return capacity;
    }

private:
    Block block;
    uint64_t head = 0;
    uint64_t tail = 0;
    uint32_t capacity = 0;

    // a division of 64 bits is slow in the 32-bit build
    uint32_t offset_of(uint64_t position) const {
        return std::has_single_bit(capacity) ? static_cast<uint32_t>(position) & (capacity - 1) : static_cast<uint32_t>(position % capacity);
    }
};

struct Allocation {
    DkMemBlock block = nullptr;
    uint32_t offset = 0;
    uint32_t size = 0;
    // index of its block in the heap
    uint32_t id = 0;

    explicit operator bool() const {
        return block != nullptr;
    }
};

// Images share large blocks, as the system runs out of resources with one block per image
class Heap {
public:
    void init(DkDevice device, uint32_t block_size, uint32_t flags);
    void destroy();

    Allocation allocate(uint32_t size, uint32_t alignment);
    void free(const Allocation &allocation);

private:
    static constexpr uint64_t MAX_IDLE_SIZE = 96 * 1024 * 1024;

    struct Shared {
        Block block;
        // offset -> size
        std::map<uint32_t, uint32_t> free_ranges;
        uint32_t used = 0;
        bool dedicated = false;
    };

    DkDevice device = nullptr;
    uint32_t block_size = 0;
    uint32_t flags = 0;
    std::vector<std::unique_ptr<Shared>> blocks;
    // Unused blocks of large images, oldest first. Giving them back each time fragments the memory of the system
    // in games that make the same images every frame.
    std::vector<uint32_t> idle_blocks;
    uint64_t idle_size = 0;

    uint32_t take_idle_block(uint32_t size);
    void trim_idle_blocks(uint64_t size_left);
    bool allocate_from(Shared &shared, uint32_t size, uint32_t alignment, uint32_t &offset);
    uint32_t add_block(uint32_t size, bool dedicated);
};

} // namespace renderer::deko3d
