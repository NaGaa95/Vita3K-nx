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

#include <renderer/deko3d/guest_mirror.h>

// The copy needs guest addresses to be host addresses (the 32-bit build): without, vertices and indices
// are copied for each draw
#ifdef VITA3K_IDENTITY_MEMORY
#include <renderer/deko3d/memory.h>

#include <mem/functions.h>
#include <mem/state.h>
#include <util/log.h>

#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include <malloc.h>

namespace renderer::deko3d {

// writes after which a page is no longer protected
static constexpr uint8_t HOT_WRITES = 3;
// A write makes all the pages that were protected together writable.
static constexpr uint32_t PROTECTED_TOGETHER = 16;
static constexpr uint32_t COMPARED_SIZE = 16;

enum PageState : uint8_t {
    Unknown,
    // since it was copied
    Written,
    Copying,
    // the same as guest memory, and protected
    Clean,
    // written so often that it is copied each time, without a protection
    Hot,
};

struct GuestMirror::Window {
    // also used by the threads that write
    struct Tracking {
        std::array<std::atomic<uint8_t>, PAGE_COUNT> state{};
    };
    using Page = std::array<uint8_t, PAGE_SIZE>;

    NvMap map{};
    uint8_t *memory = nullptr;
    std::shared_ptr<Tracking> tracking = std::make_shared<Tracking>();
    std::array<uint8_t, PAGE_COUNT> writes{};
    // of the pages that the GPU writes to: guest memory when it was last copied
    std::array<std::unique_ptr<Page>, PAGE_COUNT> copied;
};

// guest addresses are host addresses
static uint8_t *host(const Address address) {
    return reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(address));
}

GuestMirror::GuestMirror() = default;
GuestMirror::~GuestMirror() = default;

bool GuestMirror::init(const DkDevice device) {
    address_space = dkDeviceGetAddrSpace(device);
    const Result result = nvAddressSpaceAlloc(address_space, false, SIZE, &addresses);
    if (R_FAILED(result)) {
        LOG_WARN("No GPU addresses for the copy of guest memory (0x{:X})", result);
        addresses = 0;
    }
    return addresses != 0;
}

void GuestMirror::destroy() {
    for (uint32_t index = 0; index < windows.size(); index++)
        destroy_window(index);
    no_memory.fill(false);
    if (addresses)
        nvAddressSpaceFree(address_space, addresses, SIZE);
    addresses = 0;
}

bool GuestMirror::create_window(const uint32_t index) {
    if (no_memory[index])
        return false;

    auto window = std::make_unique<Window>();
    window->memory = static_cast<uint8_t *>(memalign(PAGE_SIZE, WINDOW_SIZE));
    Result result = window->memory ? 0 : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (R_SUCCEEDED(result))
        result = nvMapCreate(&window->map, window->memory, WINDOW_SIZE, address_space->page_size, NvKind_Pitch, false);
    if (R_SUCCEEDED(result)) {
        result = nvAddressSpaceMapFixed(address_space, nvMapGetHandle(&window->map), true, NvKind_Pitch, addresses + index * WINDOW_SIZE);
        if (R_FAILED(result))
            nvMapClose(&window->map);
    }
    if (R_FAILED(result)) {
        LOG_ERROR("No copy of guest memory at {} (0x{:X}): it is copied for each draw", log_hex(BASE + index * WINDOW_SIZE), result);
        if (window->memory)
            free_gpu_pages(window->memory, WINDOW_SIZE);
        no_memory[index] = true;
        return false;
    }
    windows[index] = std::move(window);
    return true;
}

void GuestMirror::destroy_window(const uint32_t index) {
    if (!windows[index])
        return;
    nvAddressSpaceUnmap(address_space, addresses + index * WINDOW_SIZE);
    nvMapClose(&windows[index]->map);
    free_gpu_pages(windows[index]->memory, WINDOW_SIZE);
    windows[index].reset();
}

DkGpuAddr GuestMirror::find(const Address address, const uint32_t size) {
    if (!addresses || !contains(address, size))
        return 0;
    const uint32_t offset = address - BASE;
    for (uint32_t index = offset / WINDOW_SIZE; index <= (offset + size - 1) / WINDOW_SIZE; index++) {
        if (!windows[index] && !create_window(index))
            return 0;
    }
    return addresses + offset;
}

void GuestMirror::copy(Window &window, const Address begin, const Address end) {
    const uint32_t offset = (begin - BASE) % WINDOW_SIZE;
    const uint8_t *const source = host(begin);
    uint8_t *const destination = window.memory + offset;
    const uint32_t size = end - begin;
    Window::Page *const copied = window.copied[offset / PAGE_SIZE].get();
    if (!copied) {
        memcpy(destination, source, size);
        return;
    }

    // only what the CPU changed, the rest can be from the GPU
    uint8_t *const before = copied->data() + offset % PAGE_SIZE;
    for (uint32_t at = 0; at < size; at += COMPARED_SIZE) {
        const uint32_t part = std::min(COMPARED_SIZE, size - at);
        if (memcmp(before + at, source + at, part) != 0) {
            memcpy(before + at, source + at, part);
            memcpy(destination + at, before + at, part);
        }
    }
}

void GuestMirror::update_window(MemState &mem, Window &window, const Address begin, const Address end) {
    const Address window_begin = begin - (begin - BASE) % WINDOW_SIZE;
    const uint32_t first_page = (begin - window_begin) / PAGE_SIZE;
    const uint32_t last_page = (end - 1 - window_begin) / PAGE_SIZE;
    auto &states = window.tracking->state;

    // protected before they are copied, so that a write during the copy is not missed
    uint32_t protected_begin = 0;
    uint32_t protected_count = 0;
    const auto protect = [&]() {
        if (protected_count == 0)
            return;
        add_protect(mem, window_begin + protected_begin * PAGE_SIZE, protected_count * PAGE_SIZE, MemPerm::ReadOnly,
            [tracking = window.tracking, from = protected_begin, to = protected_begin + protected_count](Address, bool) {
                for (uint32_t page = from; page < to; page++)
                    tracking->state[page].store(Written, std::memory_order_relaxed);
                return true;
            });
        protected_count = 0;
    };
    for (uint32_t page = first_page; page <= last_page; page++) {
        const uint8_t state = states[page].load(std::memory_order_relaxed);
        if (state == Clean || state == Hot) {
            protect();
            continue;
        }
        if (state == Written && ++window.writes[page] >= HOT_WRITES) {
            states[page].store(Hot, std::memory_order_relaxed);
            protect();
            continue;
        }
        states[page].store(Copying, std::memory_order_relaxed);
        if (page % PROTECTED_TOGETHER == 0)
            protect();
        if (protected_count++ == 0)
            protected_begin = page;
    }
    protect();

    for (uint32_t page = first_page; page <= last_page; page++) {
        uint8_t state = states[page].load(std::memory_order_relaxed);
        if (state == Clean)
            continue;
        const Address page_begin = window_begin + page * PAGE_SIZE;
        if (state == Hot) {
            copy(window, std::max(begin, page_begin), std::min(end, page_begin + PAGE_SIZE));
            continue;
        }
        copy(window, page_begin, page_begin + PAGE_SIZE);
        state = Copying;
        states[page].compare_exchange_strong(state, Clean, std::memory_order_relaxed);
    }
}

bool GuestMirror::is_current(const Address address, const uint32_t size) const {
    if (!contains(address, size))
        return false;
    const uint32_t offset = address - BASE;
    const Window *const window = windows[offset / WINDOW_SIZE].get();
    const uint32_t end = offset % WINDOW_SIZE + size;
    if (!window || end > WINDOW_SIZE)
        return false;
    const auto &states = window->tracking->state;
    for (uint32_t page = offset % WINDOW_SIZE / PAGE_SIZE; page <= (end - 1) / PAGE_SIZE; page++) {
        if (states[page].load(std::memory_order_relaxed) != Clean)
            return false;
    }
    return true;
}

bool GuestMirror::is_hot(const Address address, const uint32_t size) {
    if (!contains(address, size))
        return false;
    bool hot = false;
    const Address end = address + size;
    for (Address begin = address; begin < end;) {
        const uint32_t offset = begin - BASE;
        const uint32_t index = offset / WINDOW_SIZE;
        const Address window_begin = BASE + index * WINDOW_SIZE;
        const Address part_end = std::min(end, window_begin + WINDOW_SIZE);
        if (Window *const window = windows[index].get()) {
            const uint32_t first_page = (begin - window_begin) / PAGE_SIZE;
            const uint32_t last_page = (part_end - 1 - window_begin) / PAGE_SIZE;
            auto &states = window->tracking->state;
            for (uint32_t page = first_page; page <= last_page; page++) {
                // Pages written by GPU shader stores live in the mirror, not guest RAM.
                if (window->copied[page])
                    return false;
                const uint8_t state = states[page].load(std::memory_order_relaxed);
                if (state == Hot) {
                    hot = true;
                } else if (state == Written && window->writes[page] + 1 >= HOT_WRITES) {
                    window->writes[page]++;
                    states[page].store(Hot, std::memory_order_relaxed);
                    hot = true;
                }
            }
        }
        begin = part_end;
    }
    return hot;
}

void GuestMirror::update(MemState &mem, const Address address, const uint32_t size) {
    if (!contains(address, size))
        return;
    const Address end = address + size;
    for (Address begin = address; begin < end;) {
        const Address part_end = std::min(end, begin - (begin - BASE) % WINDOW_SIZE + WINDOW_SIZE);
        if (Window *const window = windows[(begin - BASE) / WINDOW_SIZE].get())
            update_window(mem, *window, begin, part_end);
        begin = part_end;
    }
}

void GuestMirror::keep_gpu_writes(const Address address, const uint32_t size) {
    if (!contains(address, size))
        return;
    for (Address page = address & ~(PAGE_SIZE - 1); page < address + size; page += PAGE_SIZE) {
        Window *const window = windows[(page - BASE) / WINDOW_SIZE].get();
        if (!window)
            continue;
        const uint32_t offset = (page - BASE) % WINDOW_SIZE;
        auto &copied = window->copied[offset / PAGE_SIZE];
        if (!copied) {
            copied = std::make_unique<Window::Page>();
            memcpy(copied->data(), host(page), PAGE_SIZE);
            // a hot page can be copied in part only
            memcpy(window->memory + offset, copied->data(), PAGE_SIZE);
        }
    }
}

void GuestMirror::forget(const Address address, const uint32_t size) {
    if (!contains(address, size))
        return;
    const Address end = address + size;
    for (Address page = address & ~(PAGE_SIZE - 1); page < end; page += PAGE_SIZE) {
        if (Window *const window = windows[(page - BASE) / WINDOW_SIZE].get()) {
            const uint32_t page_index = (page - BASE) % WINDOW_SIZE / PAGE_SIZE;
            window->tracking->state[page_index].store(Unknown, std::memory_order_relaxed);
            window->writes[page_index] = 0;
            window->copied[page_index].reset();
        }
    }
    for (uint32_t index = (address - BASE) / WINDOW_SIZE; index <= (end - 1 - BASE) / WINDOW_SIZE; index++) {
        no_memory[index] = false;
        if (windows[index] && std::ranges::all_of(windows[index]->tracking->state, [](const auto &state) { return state.load(std::memory_order_relaxed) == Unknown; }))
            destroy_window(index);
    }
}

} // namespace renderer::deko3d

#else

namespace renderer::deko3d {

struct GuestMirror::Window {};

GuestMirror::GuestMirror() = default;
GuestMirror::~GuestMirror() = default;

bool GuestMirror::init(DkDevice) {
    return false;
}

void GuestMirror::destroy() {}

DkGpuAddr GuestMirror::find(Address, uint32_t) {
    return 0;
}

bool GuestMirror::is_current(Address, uint32_t) const {
    return false;
}

bool GuestMirror::is_hot(Address, uint32_t) {
    return false;
}

void GuestMirror::update(MemState &, Address, uint32_t) {}

void GuestMirror::keep_gpu_writes(Address, uint32_t) {}

void GuestMirror::forget(Address, uint32_t) {}

} // namespace renderer::deko3d

#endif
