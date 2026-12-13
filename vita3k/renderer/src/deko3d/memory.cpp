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

#include <renderer/deko3d/memory.h>

#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <unordered_map>

#include <malloc.h>

#include <switch.h>

namespace renderer::deko3d {

bool is_gpu_only(const uint32_t flags) {
#ifdef __SWITCH2__
    return false;
#else
    // the CPU always gets access to code
    return (flags & (DkMemBlockFlags_CpuAccessMask | DkMemBlockFlags_Code)) == 0;
#endif
}

uint32_t gpu_only_flags(const uint32_t flags) {
    return is_gpu_only(flags) ? flags | DkMemBlockFlags_CpuCached : flags;
}

void flush_gpu_only(DkMemBlock block) {
    if (block)
        dkMemBlockFlushCpuCache(block, 0, dkMemBlockGetSize(block));
}

// false when some of it is still uncached
static bool make_cached(const uintptr_t begin, const uintptr_t end) {
    bool is_cached = true;
    for (uintptr_t address = begin; address < end;) {
        MemoryInfo info{};
        u32 page_info = 0;
        if (R_FAILED(svcQueryMemory(&info, &page_info, address)))
            return false;
        const uint64_t region_end = std::min<uint64_t>(info.addr + info.size, end);
        if (region_end <= address)
            return false;
        if (info.attr & MemAttr_IsUncached) {
            const Result result = svcSetMemoryAttribute(reinterpret_cast<void *>(address), static_cast<size_t>(region_end - address), MemAttr_IsUncached, 0);
            LOG_ERROR("GPU memory at {} ({} KiB, attributes 0x{:X}) was still uncached when it was freed: 0x{:X}",
                log_hex(address), (region_end - address) / 1024, static_cast<uint32_t>(info.attr), result);
            is_cached = is_cached && R_SUCCEEDED(result);
        }
        address = static_cast<uintptr_t>(region_end);
    }
    return is_cached;
}

void free_gpu_pages(void *memory, const size_t size) {
#ifndef __SWITCH2__
    const uintptr_t address = reinterpret_cast<uintptr_t>(memory);
    if (memory && !make_cached(address, address + size)) {
        LOG_ERROR("GPU memory at {} ({} KiB) is not used again", log_hex(address), size / 1024);
        return;
    }
#endif
    std::free(memory);
}

// the sizes of the blocks the library made, the rest of its memory is never uncached
static std::mutex device_blocks_mutex;
static std::unordered_map<void *, size_t> device_blocks;

DkResult allocate_device_memory(void *, const size_t alignment, size_t size, void **memory) {
    const bool is_block = alignment >= DK_MEMBLOCK_ALIGNMENT;
    size = align(size, alignment);
    *memory = memalign(alignment, size);
    if (!*memory)
        return DkResult_OutOfMemory;
    if (is_block) {
        const std::lock_guard<std::mutex> lock(device_blocks_mutex);
        device_blocks.insert_or_assign(*memory, size);
    }
    return DkResult_Success;
}

void free_device_memory(void *, void *memory) {
    size_t block_size = 0;
    if (reinterpret_cast<uintptr_t>(memory) % DK_MEMBLOCK_ALIGNMENT == 0) {
        const std::lock_guard<std::mutex> lock(device_blocks_mutex);
        if (const auto it = device_blocks.find(memory); it != device_blocks.end()) {
            block_size = it->second;
            device_blocks.erase(it);
        }
    }
    if (block_size)
        free_gpu_pages(memory, block_size);
    else
        std::free(memory);
}

bool has_memory(const uint32_t size) {
    void *const memory = memalign(DK_MEMBLOCK_ALIGNMENT, size);
    std::free(memory);
    return memory != nullptr;
}

bool Block::create(DkDevice device, uint32_t wanted_size, uint32_t flags, void *storage) {
    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, align(wanted_size, static_cast<uint32_t>(DK_MEMBLOCK_ALIGNMENT)));
    maker.flags = gpu_only_flags(flags);
    maker.storage = storage;
    if (storage || has_memory(maker.size))
        handle = dkMemBlockCreate(&maker);
    if (!handle) {
        LOG_ERROR("Could not create a {} KiB memory block (flags {:#x})", maker.size / 1024, flags);
        return false;
    }
    if (is_gpu_only(flags))
        flush_gpu_only(handle);
    cpu = is_gpu_only(flags) ? nullptr : static_cast<uint8_t *>(dkMemBlockGetCpuAddr(handle));
    gpu = (flags & DkMemBlockFlags_GpuAccessMask) ? dkMemBlockGetGpuAddr(handle) : DK_GPU_ADDR_INVALID;
    size = maker.size;
    return true;
}

void Block::destroy() {
    if (handle)
        dkMemBlockDestroy(handle);
    *this = {};
}

bool Ring::create(DkDevice device, uint32_t wanted_capacity, const char *ring_name, uint32_t ring_alignment, bool cpu_cached) {
    name = ring_name;
    alignment = ring_alignment;
    if (!block.create(device, wanted_capacity, (cpu_cached ? DkMemBlockFlags_CpuCached : DkMemBlockFlags_CpuUncached) | DkMemBlockFlags_GpuCached))
        return false;
    capacity = block.size;
    head = tail = 0;
    return true;
}

void Ring::destroy() {
    block.destroy();
    capacity = 0;
    head = tail = 0;
}

uint8_t *Ring::allocate(uint32_t size, DkGpuAddr &address, uint32_t before) {
    before = align(before, alignment);
    if (size > capacity || before > capacity - size) {
        LOG_ERROR_ONCE("{} bytes do not fit in the {} ring", size, name);
        return nullptr;
    }

    while (true) {
        uint64_t start = align(head, static_cast<uint64_t>(alignment));
        if (static_cast<uint64_t>(offset_of(start)) + size > capacity)
            start += capacity - offset_of(start);
        if (offset_of(start) < before)
            start += before - offset_of(start);

        if (start + size - tail <= capacity) {
            head = start + size;
            const uint32_t offset = offset_of(start);
            address = block.gpu + offset;
            return block.cpu + offset;
        }

        if (!make_room || !make_room()) {
            LOG_ERROR_ONCE("The {} ring is full of work that is not submitted yet", name);
            return nullptr;
        }
    }
}

void Heap::init(DkDevice heap_device, uint32_t heap_block_size, uint32_t heap_flags) {
    device = heap_device;
    block_size = heap_block_size;
    flags = heap_flags;
}

void Heap::destroy() {
    for (auto &shared : blocks) {
        if (shared)
            shared->block.destroy();
    }
    blocks.clear();
    idle_blocks.clear();
    idle_size = 0;
}

uint32_t Heap::take_idle_block(const uint32_t size) {
    auto best = idle_blocks.end();
    for (auto it = idle_blocks.begin(); it != idle_blocks.end(); ++it) {
        const uint32_t block_bytes = blocks[*it]->block.size;
        if (block_bytes >= size && block_bytes - size <= size / 4 && (best == idle_blocks.end() || block_bytes < blocks[*best]->block.size))
            best = it;
    }
    if (best == idle_blocks.end())
        return ~0U;

    const uint32_t id = *best;
    idle_blocks.erase(best);
    idle_size -= blocks[id]->block.size;
    return id;
}

void Heap::trim_idle_blocks(const uint64_t size_left) {
    while (idle_size > size_left) {
        const uint32_t id = idle_blocks.front();
        idle_blocks.erase(idle_blocks.begin());
        idle_size -= blocks[id]->block.size;
        blocks[id]->block.destroy();
        blocks[id].reset();
    }
}

bool Heap::allocate_from(Shared &shared, uint32_t size, uint32_t alignment, uint32_t &offset) {
    for (auto it = shared.free_ranges.begin(); it != shared.free_ranges.end(); ++it) {
        const uint32_t start = align(it->first, alignment);
        const uint32_t end = it->first + it->second;
        if (start > end || end - start < size)
            continue;

        const uint32_t range_start = it->first;
        shared.free_ranges.erase(it);
        if (start > range_start)
            shared.free_ranges.emplace(range_start, start - range_start);
        if (end > start + size)
            shared.free_ranges.emplace(start + size, end - start - size);
        shared.used += size;
        offset = start;
        return true;
    }
    return false;
}

uint32_t Heap::add_block(uint32_t size, bool dedicated) {
    if (!has_memory(size))
        trim_idle_blocks(0);
    auto shared = std::make_unique<Shared>();
    if (!shared->block.create(device, size, flags))
        return ~0U;
    shared->dedicated = dedicated;
    shared->free_ranges.emplace(0, shared->block.size);

    // ids stay valid, so free slots are reused
    for (uint32_t id = 0; id < blocks.size(); id++) {
        if (!blocks[id]) {
            blocks[id] = std::move(shared);
            return id;
        }
    }
    blocks.push_back(std::move(shared));
    return static_cast<uint32_t>(blocks.size() - 1);
}

Allocation Heap::allocate(uint32_t size, uint32_t alignment) {
    size = align(size, 0x200U);
    alignment = std::max(alignment, 0x200U);

    uint32_t id = ~0U;
    uint32_t offset = 0;
    const bool dedicated = size > block_size / 2;
    if (dedicated) {
        id = take_idle_block(size);
        if (id != ~0U)
            allocate_from(*blocks[id], size, alignment, offset);
    } else {
        for (uint32_t i = 0; i < blocks.size() && id == ~0U; i++) {
            if (blocks[i] && !blocks[i]->dedicated && allocate_from(*blocks[i], size, alignment, offset))
                id = i;
        }
    }
    if (id == ~0U) {
        id = add_block(dedicated ? size : block_size, dedicated);
        if (id == ~0U || !allocate_from(*blocks[id], size, alignment, offset))
            return {};
    }

    return { blocks[id]->block.handle, offset, size, id };
}

void Heap::free(const Allocation &allocation) {
    if (!allocation || allocation.id >= blocks.size() || !blocks[allocation.id])
        return;

    Shared &shared = *blocks[allocation.id];
    shared.used -= allocation.size;
    if (shared.dedicated) {
        shared.free_ranges.clear();
        shared.free_ranges.emplace(0, shared.block.size);
        idle_blocks.push_back(allocation.id);
        idle_size += shared.block.size;
        trim_idle_blocks(MAX_IDLE_SIZE);
        return;
    }

    auto [it, inserted] = shared.free_ranges.emplace(allocation.offset, allocation.size);
    if (const auto next = std::next(it); next != shared.free_ranges.end() && it->first + it->second == next->first) {
        it->second += next->second;
        shared.free_ranges.erase(next);
    }
    if (it != shared.free_ranges.begin()) {
        const auto previous = std::prev(it);
        if (previous->first + previous->second == it->first) {
            previous->second += it->second;
            shared.free_ranges.erase(it);
        }
    }
}

} // namespace renderer::deko3d
