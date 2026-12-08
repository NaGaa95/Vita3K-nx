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

// The linker sends malloc and the others here (--wrap), so that libraries use the private heaps too

#include <util/private_heap.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>

#include <malloc.h>

extern "C" {
// where the memory of malloc begins
extern char *fake_heap_start;
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *memory, size_t size);
void __real_free(void *memory);
}

namespace private_heap {

namespace {

constexpr size_t MAX_HEAPS = 1024;
constexpr uint32_t CHUNK_SHIFT = 18;
constexpr size_t CHUNK_SIZE = size_t(1) << CHUNK_SHIFT;
// with the 8 bytes of malloc's header, chunks follow each other without a hole
constexpr size_t CHUNK_REQUEST = CHUNK_SIZE - 8;
constexpr size_t MAX_CHUNKS = 1024;
constexpr size_t UNIT_SIZE = 64 * 1024;
constexpr size_t CHUNK_UNITS = CHUNK_SIZE / UNIT_SIZE;
constexpr size_t MAX_MARKS = (uint64_t(16) << 30) >> CHUNK_SHIFT;

constexpr size_t MAX_SIZE = 16 * 1024;
constexpr size_t SMALL_CLASSES = 32;
constexpr size_t CLASS_COUNT = SMALL_CLASSES + 5 * 4;

// 16 bytes apart up to 512, then four sizes for each power of two
constexpr uint32_t class_of(size_t size) {
    if (size <= 512)
        return size ? static_cast<uint32_t>((size - 1) / 16) : 0;
    const uint32_t bits = std::bit_width(size - 1);
    return static_cast<uint32_t>(SMALL_CLASSES + (bits - 10) * 4 + (((size - 1) >> (bits - 3)) & 3));
}

constexpr size_t class_size(uint32_t index) {
    if (index < SMALL_CLASSES)
        return (index + 1) * 16;
    const uint32_t bits = (index - SMALL_CLASSES) / 4 + 10;
    return (size_t(1) << (bits - 1)) + (((index - SMALL_CLASSES) & 3) + 1) * (size_t(1) << (bits - 3));
}
static_assert(class_of(512) == 31 && class_size(31) == 512 && class_of(513) == 32 && class_size(32) == 640 && class_size(class_of(MAX_SIZE)) == MAX_SIZE
    && class_of(MAX_SIZE) == CLASS_COUNT - 1);

// header of each allocation
struct alignas(16) Block {
    uint16_t size_class;
    uint16_t heap;
    uint32_t unit;
    Block *next;

    void *memory() { return this + 1; }
    static Block *of(void *memory) { return static_cast<Block *>(memory) - 1; }
};
static_assert(sizeof(Block) == 16);

struct Unit {
    uint32_t used_blocks = 0;
    // no block was made in it yet
    bool is_empty = true;
};

} // namespace

struct Heap {
    uint16_t index = 0;
    std::array<Block *, CLASS_COUNT> free_blocks{};
    std::array<uint8_t *, MAX_CHUNKS> chunks{};
    std::array<Unit, MAX_CHUNKS * CHUNK_UNITS> units{};
    // where the next block is made
    uint32_t unit = 0;
    // none is empty before this one
    uint32_t first_empty = 0;
    uint8_t *next = nullptr;
    uint8_t *end = nullptr;
    Heap *next_unused = nullptr;
    // freed by other threads
    alignas(64) std::atomic<Block *> returned{ nullptr };
};

namespace {

std::mutex heaps_mutex;
std::array<std::atomic<Heap *>, MAX_HEAPS> heaps;
size_t heap_count = 0;
Heap *unused_heaps = nullptr;

std::array<std::atomic<bool>, MAX_MARKS> is_heap_chunk;
std::atomic<uintptr_t> marks_base{ 0 };
constinit thread_local Heap *current = nullptr;

size_t mark_of(const void *memory) {
    return (reinterpret_cast<uintptr_t>(memory) - marks_base.load(std::memory_order_relaxed)) >> CHUNK_SHIFT;
}

bool is_heap_memory(const void *memory) {
    const size_t mark = mark_of(memory);
    return mark < MAX_MARKS && is_heap_chunk[mark].load(std::memory_order_relaxed);
}

void free_block(Heap &heap, Block *block) {
    heap.units[block->unit].used_blocks--;
    block->next = heap.free_blocks[block->size_class];
    heap.free_blocks[block->size_class] = block;
}

void take_returned(Heap &heap) {
    Block *block = heap.returned.exchange(nullptr, std::memory_order_acquire);
    while (block) {
        Block *const following = block->next;
        free_block(heap, block);
        block = following;
    }
}

bool add_chunk(Heap &heap, size_t index) {
    auto *const memory = static_cast<uint8_t *>(memalign(CHUNK_SIZE, CHUNK_REQUEST));
    if (!memory)
        return false;
    if (mark_of(memory) >= MAX_MARKS) {
        __real_free(memory);
        return false;
    }
    is_heap_chunk[mark_of(memory)].store(true, std::memory_order_relaxed);
    heap.chunks[index] = memory;
    return true;
}

bool next_unit(Heap &heap) {
    uint32_t index = heap.first_empty;
    while (index < heap.units.size() && !(heap.chunks[index / CHUNK_UNITS] && heap.units[index].is_empty))
        index++;
    heap.first_empty = index;
    if (index == heap.units.size()) {
        const size_t chunk = std::ranges::find(heap.chunks, nullptr) - heap.chunks.begin();
        if (chunk == heap.chunks.size() || !add_chunk(heap, chunk))
            return false;
        index = static_cast<uint32_t>(chunk * CHUNK_UNITS);
        heap.first_empty = index;
    }
    heap.units[index].is_empty = false;
    heap.unit = index;
    heap.next = heap.chunks[index / CHUNK_UNITS] + (index % CHUNK_UNITS) * UNIT_SIZE;
    // the last block of a chunk must end before CHUNK_REQUEST
    heap.end = heap.next + UNIT_SIZE - (index % CHUNK_UNITS == CHUNK_UNITS - 1 ? 16 : 0);
    return true;
}

// null when it has to come from malloc
void *allocate(Heap &heap, size_t size) {
    if (size > MAX_SIZE)
        return nullptr;
    const uint32_t size_class = class_of(size);
    Block *&list = heap.free_blocks[size_class];
    if (!list && heap.returned.load(std::memory_order_relaxed))
        take_returned(heap);
    Block *block = list;
    if (block) {
        list = block->next;
    } else {
        const size_t needed = sizeof(Block) + class_size(size_class);
        if (static_cast<size_t>(heap.end - heap.next) < needed && !next_unit(heap))
            return nullptr;
        block = new (heap.next) Block{ static_cast<uint16_t>(size_class), heap.index, heap.unit, nullptr };
        heap.next += needed;
    }
    heap.units[block->unit].used_blocks++;
    return block->memory();
}

void release(void *memory) {
    Block *const block = Block::of(memory);
    Heap &heap = *heaps[block->heap].load(std::memory_order_relaxed);
    if (&heap == current) {
        free_block(heap, block);
        return;
    }
    block->next = heap.returned.load(std::memory_order_relaxed);
    while (!heap.returned.compare_exchange_weak(block->next, block, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

} // namespace

Heap *take() {
    const std::lock_guard<std::mutex> lock(heaps_mutex);
    if (unused_heaps)
        return std::exchange(unused_heaps, unused_heaps->next_unused);
    if (heap_count == MAX_HEAPS)
        return nullptr;
    Heap *const heap = new (std::nothrow) Heap;
    if (!heap)
        return nullptr;
    marks_base.store(reinterpret_cast<uintptr_t>(fake_heap_start) & ~(CHUNK_SIZE - 1), std::memory_order_relaxed);
    heap->index = static_cast<uint16_t>(heap_count);
    heaps[heap_count++].store(heap, std::memory_order_relaxed);
    return heap;
}

void give_back(Heap *heap) {
    if (!heap)
        return;
    trim(heap, true);
    const std::lock_guard<std::mutex> lock(heaps_mutex);
    heap->next_unused = std::exchange(unused_heaps, heap);
}

Heap *use(Heap *heap) {
    return std::exchange(current, heap);
}

void trim(Heap *used, bool to_malloc) {
    if (!used)
        return;
    Heap &heap = *used;
    take_returned(heap);

    const auto is_unused = [](const Unit &unit) { return !unit.is_empty && unit.used_blocks == 0; };
    if (std::ranges::any_of(heap.units, is_unused)) {
        for (Block *&list : heap.free_blocks) {
            Block **link = &list;
            while (Block *const block = *link) {
                if (heap.units[block->unit].used_blocks == 0)
                    *link = block->next;
                else
                    link = &block->next;
            }
        }
        if (is_unused(heap.units[heap.unit]))
            heap.next = heap.end = nullptr;
        for (Unit &unit : heap.units)
            unit.is_empty |= is_unused(unit);
        heap.first_empty = 0;
    }

    if (!to_malloc)
        return;
    for (size_t i = 0; i < heap.chunks.size(); i++) {
        const auto units = heap.units.begin() + i * CHUNK_UNITS;
        if (!heap.chunks[i] || !std::all_of(units, units + CHUNK_UNITS, [](const Unit &unit) { return unit.is_empty; }))
            continue;
        is_heap_chunk[mark_of(heap.chunks[i])].store(false, std::memory_order_relaxed);
        __real_free(heap.chunks[i]);
        heap.chunks[i] = nullptr;
    }
}

} // namespace private_heap

using namespace private_heap;

extern "C" {

__attribute__((used)) void *__wrap_malloc(size_t size) {
    if (Heap *const heap = current) [[unlikely]] {
        if (void *const memory = allocate(*heap, size))
            return memory;
    }
    return __real_malloc(size);
}

__attribute__((used)) void __wrap_free(void *memory) {
    if (is_heap_memory(memory)) [[unlikely]]
        release(memory);
    else
        __real_free(memory);
}

__attribute__((used)) void *__wrap_calloc(size_t count, size_t size) {
    size_t total;
    if (Heap *const heap = current; heap && !__builtin_mul_overflow(count, size, &total)) [[unlikely]] {
        if (void *const memory = allocate(*heap, total))
            return memset(memory, 0, total);
    }
    return __real_calloc(count, size);
}

__attribute__((used)) void *__wrap_realloc(void *memory, size_t size) {
    if (!memory)
        return __wrap_malloc(size);
    if (!is_heap_memory(memory)) [[likely]]
        return __real_realloc(memory, size);
    if (size == 0) {
        release(memory);
        return nullptr;
    }

    const size_t old_size = class_size(Block::of(memory)->size_class);
    if (size <= old_size && size > old_size / 4)
        return memory;
    void *const moved = __wrap_malloc(size);
    if (!moved)
        return nullptr;
    memcpy(moved, memory, std::min(size, old_size));
    release(memory);
    return moved;
}

} // extern "C"
