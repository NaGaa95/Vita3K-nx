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

#include <malloc.h>

namespace renderer::deko3d {

bool has_memory(const uint32_t size) {
    void *const memory = memalign(DK_MEMBLOCK_ALIGNMENT, size);
    std::free(memory);
    return memory != nullptr;
}

bool Block::create(DkDevice device, uint32_t wanted_size, uint32_t flags, void *storage) {
    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, align(wanted_size, static_cast<uint32_t>(DK_MEMBLOCK_ALIGNMENT)));
    maker.flags = flags;
    maker.storage = storage;
    if (storage || has_memory(maker.size))
        handle = dkMemBlockCreate(&maker);
    if (!handle) {
        LOG_ERROR("Could not create a {} KiB memory block (flags {:#x})", maker.size / 1024, flags);
        return false;
    }
    cpu = static_cast<uint8_t *>(dkMemBlockGetCpuAddr(handle));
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
