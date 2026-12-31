// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <util/switch_overlay.h>

#if defined(__SWITCH__) && !defined(__SWITCH2__)
#include <switch.h>
#include <util/log.h>
#include <util/switch_thread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>

#ifdef VITA3K_SWITCH32
// boot.log, which keeps every start (vista.log keeps two, and a HOME menu
// shortcut's start uses both); weak, for programs without it.
extern "C" void switch32_boot_note(const char *fmt, ...) __attribute__((weak, format(printf, 1, 2)));
#define OVERLAY_BOOT_NOTE(...) (switch32_boot_note ? switch32_boot_note(__VA_ARGS__) : void())
#else
#define OVERLAY_BOOT_NOTE(...) ((void)0)
#endif

namespace switch_overlay {
namespace {
constexpr uint32_t magic = 0x465053;
constexpr size_t page_size = 0x1000;

struct ResolutionCalls { uint16_t width, height, calls; } __attribute__((packed));
struct FpsBlock {
    uint32_t magic;
    uint8_t fps;
    float average;
    bool active;
    uint8_t locked, mode, zero_sync, patch, api;
    uint32_t ticks[10];
    uint8_t buffers, set_buffers, active_buffers, set_active_buffers, display_sync;
    ResolutionCalls render[8], viewport[8];
    bool original_refresh, no_docked_60, suspend;
    uint8_t refresh;
    float read_speed;
    uint8_t locked_docked;
    uint64_t frame_number;
    int8_t expected_buffers;
} __attribute__((packed));
static_assert(sizeof(FpsBlock) == 174);
static_assert(offsetof(FpsBlock, ticks) == 15);
static_assert(offsetof(FpsBlock, frame_number) == 165);

Thread publisher{};
UEvent wake{};
bool running = false;
std::atomic<bool> stopping{false};
std::atomic<uint64_t> frame_count{0}, previous_tick{0};
std::atomic<uint32_t> resolution{0};
std::atomic<uint8_t> graphics_api{0};
std::array<std::atomic<uint32_t>, 10> frame_ticks{};
SharedMemory shared{};
uint8_t *page = nullptr;
volatile FpsBlock *block = nullptr;
// The block for the game's frames to mark active (block, published once set).
std::atomic<volatile FpsBlock *> frame_block{nullptr};

// How attaching went, for the log: the first attach runs before logging
// starts, so it is written out on the game's first frame.
struct AttachReport {
    Result port_rc = 0, memory_rc = 0, reserve_rc = 0;
    const char *port = nullptr; // the port that answered
    s64 sessions = -1, session_limit = -1;
    int passes = 0;
    bool released_sm = false, reserved = false;
    Result sm_rc = 0; // sm's reconnect, when it was let go
    Result raise_rc = -1; // raising the session limit (-1: not needed)
    long offset = -1; // the block's offset in the page
    // Neither of SaltyNX's ports exists: it is not installed. (Not port_rc, which is
    // the last port's: a SaltySD port only busy at the start is not this.)
    bool not_installed = false;
};
AttachReport report{};
std::atomic<bool> first_frame_logged{false};
std::atomic<unsigned> overlay_reads{0}, retries{0};

void set_block(volatile FpsBlock *b) {
    block = b;
    frame_block.store(b, std::memory_order_release);
}

volatile FpsBlock *find_block() {
    if (!page)
        return nullptr;
    for (size_t offset = 0; offset + sizeof(FpsBlock) <= page_size; offset += 4) {
        uint32_t value;
        std::memcpy(&value, page + offset, sizeof(value));
        if (value == magic)
            return reinterpret_cast<volatile FpsBlock *>(page + offset);
    }
    return nullptr;
}

bool make_session_room(bool early) {
    u64 raw = 0;
    if (R_FAILED(svcGetInfo(&raw, InfoType_ResourceLimit, INVALID_HANDLE, 0)))
        return false;
    Handle limit = Handle(raw);
    s64 current = 0, maximum = 0;
    bool room = R_FAILED(svcGetResourceLimitCurrentValue(&current, limit, LimitableResource_Sessions))
        || R_FAILED(svcGetResourceLimitLimitValue(&maximum, limit, LimitableResource_Sessions)) || current < maximum;
    report.sessions = current;
    report.session_limit = maximum;
    // No session to spare (the 32-bit build's process has none: 1 of 1): the
    // limit goes up by four, so SaltyNX's port can be reached at any time
    // without letting sm go. The 32-bit build's NPDM grants 0x7E for this
    // (vita3k32.json; it starts as its icon's own program, where libnx hints
    // every syscall, so it must really be granted there).
    if (!room && envIsSyscallHinted(0x7E)) {
        report.raise_rc = svcSetResourceLimitLimitValue(limit, LimitableResource_Sessions, maximum + 4);
        room = R_SUCCEEDED(report.raise_rc);
    }
    svcCloseHandle(limit);
    return !room && early;
}

// One try at each of SaltyNX's ports; true once there is a block.
bool attach_once() {
    report.not_installed = true;
    for (const char *name : {"SaltySD", "InjectServ"}) {
        Handle handle = INVALID_HANDLE;
        report.port_rc = svcConnectToNamedPort(&handle, name);
        if (report.port_rc != KERNELRESULT(NotFound))
            report.not_installed = false;
        if (R_FAILED(report.port_rc))
            continue;
        report.port = name;
        Service service{};
        service.session = handle;
        if (!page) {
            Handle memory = INVALID_HANDLE;
            const Result result = serviceDispatch(&service, 7, .in_send_pid = true,
                .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &memory);
            report.memory_rc = result;
            if (R_SUCCEEDED(result)) {
                shmemLoadRemote(&shared, memory, page_size, Perm_Rw);
                if (R_SUCCEEDED(shmemMap(&shared)))
                    page = static_cast<uint8_t *>(shmemGetAddr(&shared));
                else
                    shmemClose(&shared);
            }
        }
        volatile FpsBlock *found = find_block();
        if (page && !found) {
            // Current NX-FPS extends the 174-byte prefix with performance counters
            // (310 bytes, rounded up to a 4-byte multiple so a second reserve
            // after offset == 0 lands on a 4-byte aligned offset).
            constexpr u64 allocation_size = 312;
            u64 offset = 0;
            report.reserve_rc = serviceDispatchInOut(&service, 6, allocation_size, offset, .in_send_pid = true);
            // Not the page's first place: a block there was wiped again and again
            // (every ~10 ms on one console, and as a shortcut's game began on
            // another), while blocks further in stayed. The next one is taken.
            if (R_SUCCEEDED(report.reserve_rc) && offset == 0)
                report.reserve_rc = serviceDispatchInOut(&service, 6, allocation_size, offset, .in_send_pid = true);
            if (R_SUCCEEDED(report.reserve_rc) && offset != 0 && offset <= page_size - allocation_size && offset % 4 == 0) {
                std::memset(page + offset, 0, allocation_size);
                found = reinterpret_cast<volatile FpsBlock *>(page + offset);
                found->magic = magic;
                report.reserved = true;
            }
        }
        const u64 zero = 0;
        serviceDispatchIn(&service, 0, zero, .in_send_pid = true);
        svcCloseHandle(handle);
        if (found) {
            report.offset = long(reinterpret_cast<const volatile uint8_t *>(found) - page);
            set_block(found);
            return true;
        }
    }
    return false;
}

// The first attach (at start, before other threads) tries for up to 200 ms:
// SaltyNX's port serves one session at a time and may be busy as the program
// starts. Later ones (the publisher's) try once.
void attach(bool early = false) {
    if (volatile FpsBlock *found = find_block()) {
        report.offset = long(reinterpret_cast<const volatile uint8_t *>(found) - page);
        set_block(found);
        return;
    }
    // Tried first with sm's session kept. Only when that fails and the process
    // has no session to spare is sm let go for a moment (the first attach
    // only, while one thread runs), and then it must come back: every service
    // Vista opens later goes through it (a failed reconnect left the GPU's
    // with an invalid handle, 0xE401, and a game that could not start).
    const bool no_room = make_session_room(early);
    const int passes = early ? 20 : 1;
    bool released = false;
    for (int pass = 0; pass < passes; ++pass) {
        report.passes = pass + 1;
        if (attach_once())
            break;
        // Neither port exists: SaltyNX is not installed.
        if (report.not_installed)
            break;
        if (no_room && !released) {
            smExit();
            released = true;
            continue;
        }
        if (pass + 1 < passes)
            svcSleepThread(10'000'000);
    }
    report.released_sm = released;
    if (released) {
        Result rc = smInitialize();
        for (int i = 0; R_FAILED(rc) && i < 100; ++i) {
            svcSleepThread(10'000'000);
            rc = smInitialize();
        }
        report.sm_rc = rc;
    }
}

void log_report(const char *when) {
    u64 program = 0;
    svcGetInfo(&program, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    OVERLAY_BOOT_NOTE("saltynx (%s, %016llX): %s, offset 0x%lX, port 0x%X%s%s, memory 0x%X, reserve 0x%X, %d tries, sessions %lld/%lld%s", when,
        static_cast<unsigned long long>(program), block ? "FPS block" : "NO FPS block", report.offset, report.port_rc,
        report.port ? " via " : "", report.port ? report.port : "", report.memory_rc, report.reserve_rc, report.passes,
        static_cast<long long>(report.sessions), static_cast<long long>(report.session_limit), report.released_sm ? ", sm let go" : "");
    if (block)
        LOG_INFO("SaltyNX ({}): FPS block at offset 0x{:X} ({}) through {}, {} tr{}; sessions {}/{}{}", when, report.offset,
            report.reserved ? "new" : "found in the page", report.port ? report.port : "?", report.passes,
            report.passes == 1 ? "y" : "ies", report.sessions, report.session_limit, report.released_sm ? ", sm: let go for it" : "");
    else if (report.not_installed)
        LOG_INFO("SaltyNX ({}): not installed (no SaltySD or InjectServ port)", when);
    else
        LOG_WARN("SaltyNX ({}): no FPS block (port 0x{:X}{}{}, memory 0x{:X}, reserve 0x{:X}, {} tr{}); sessions {}/{}{}", when,
            report.port_rc, report.port ? " via " : "", report.port ? report.port : "", report.memory_rc, report.reserve_rc,
            report.passes, report.passes == 1 ? "y" : "ies", report.sessions, report.session_limit,
            report.released_sm ? ", sm: let go for it" : "");
}

void publish() {
    if (!block || block->magic != magic)
        return;
    // An overlay opening clears it and waits 100 ms for it to come back.
    if (!block->active) {
        const unsigned reads = overlay_reads.fetch_add(1, std::memory_order_relaxed) + 1;
        if (reads <= 10 || reads % 200 == 0)
            LOG_INFO("SaltyNX: an overlay is reading the FPS block (frame {}, read {})", frame_count.load(std::memory_order_relaxed), reads);
    }
    const uint64_t frames = frame_count.load(std::memory_order_acquire);
    const uint64_t last = previous_tick.load(std::memory_order_relaxed);
    const bool recent = last && armGetSystemTick() - last < armGetSystemTickFreq();
    uint64_t sum = 0;
    unsigned count = 0;
    for (unsigned i = 0; i < frame_ticks.size(); ++i) {
        const auto ticks = frame_ticks[i].load(std::memory_order_relaxed);
        if (ticks) { sum += ticks; ++count; }
    }
    const float average = recent && sum ? float(double(armGetSystemTickFreq()) * count / sum) : 0.0f;
    const uint32_t estimate = average > 0 ? uint32_t(average + 0.5f) : 0;
    block->fps = uint8_t(std::min(estimate, 255u));
    block->average = average;
    block->frame_number = frames;
    block->api = graphics_api.load(std::memory_order_relaxed);
    const uint32_t fallback = estimate ? uint32_t(armGetSystemTickFreq() / estimate) : uint32_t(armGetSystemTickFreq());
    for (unsigned i = 0; i < frame_ticks.size(); ++i) {
        const auto ticks = frame_ticks[i].load(std::memory_order_relaxed);
        block->ticks[i] = recent && ticks ? ticks : fallback;
    }
    const uint32_t size = resolution.load(std::memory_order_relaxed);
    for (unsigned i = 1; i < 8; ++i) {
        block->render[i].calls = 0;
        block->viewport[i].calls = 0;
    }
    if (size) {
        block->render[0].width = uint16_t(size);
        block->viewport[0].width = uint16_t(size);
        block->render[0].height = uint16_t(size >> 16);
        block->viewport[0].height = uint16_t(size >> 16);
        block->render[0].calls = uint16_t(std::clamp(estimate, 1u, 65534u));
        block->viewport[0].calls = uint16_t(std::clamp(estimate, 1u, 65534u));
    }
    block->active = true;
}

void run(void *) {
    switch_pin_to_app_cores("SaltyNX publisher");
    unsigned attempts = 0;
    unsigned rewrites = 0, burst = 0, moves = 0;
    uint64_t burst_start = 0;
    while (!stopping.load(std::memory_order_acquire)) {
        if (block && block->magic != magic) {
            // Wiped from the page after attaching (a HOME menu shortcut's start,
            // as its game began). Asking SaltyNX for another needs a session the
            // process has none to spare for (0x10801), but the page is still
            // mapped: the block is written again where it was. One application
            // runs at a time, so nothing else is using that place.
            ++rewrites;
            // Cleared over and over (more than 20 times in a second): that place
            // is not ours to keep, so a new block is asked for (the session
            // limit was raised, so SaltyNX can be reached now). Else it is
            // written again where it was.
            const uint64_t now = armGetSystemTick();
            if (!burst_start || now - burst_start > armGetSystemTickFreq()) {
                burst_start = now;
                burst = 0;
            }
            if (++burst > 20 && moves < 3) {
                ++moves;
                burst = 0;
                const long from = report.offset;
                set_block(nullptr);
                report = {};
                attach();
                LOG_INFO("SaltyNX: the FPS block at 0x{:X} was cleared over and over; now at 0x{:X}", from, report.offset);
                OVERLAY_BOOT_NOTE("saltynx: the FPS block at 0x%lX was cleared over and over; moved to 0x%lX (%s)", from, report.offset,
                    block ? "ok" : "no block");
                continue;
            }
            block->magic = magic;
            block->active = true;
            // A few lines, then one at each power of ten: the log stays short.
            bool power_of_ten = false;
            for (unsigned p = 10; p <= rewrites && p != 0; p *= 10)
                power_of_ten |= p == rewrites;
            if (rewrites <= 3 || power_of_ten) {
                LOG_INFO("SaltyNX: the FPS block was cleared from the page; written again at 0x{:X} ({})", report.offset, rewrites);
                OVERLAY_BOOT_NOTE("saltynx: the FPS block was cleared; written again (%u)", rewrites);
            }
        }
        if (!block && attempts++ % 20 == 0) {
            report = {};
            attach();
            const unsigned n = retries.fetch_add(1, std::memory_order_relaxed);
            if (first_frame_logged.load(std::memory_order_relaxed) && (block || n < 5 || n % 60 == 0))
                log_report("retry");
            if (!block && report.not_installed)
                break;
        }
        publish();
        // Every 10 ms: an overlay clears the block's active flag and takes the
        // game for one without the plugin unless it is back within about
        // 100 ms (Status Monitor Deux checked every ~55 ms while a game was
        // still loading, with no frames to set it).
        waitSingle(waiterForUEvent(&wake), 10'000'000);
    }
    if (block && block->magic == magic)
        block->active = false;
}
}

void start() {
    if (running)
        return;
    frame_count.store(0, std::memory_order_relaxed);
    previous_tick.store(0, std::memory_order_relaxed);
    resolution.store(0, std::memory_order_relaxed);
    graphics_api.store(0, std::memory_order_relaxed);
    for (auto &ticks : frame_ticks)
        ticks.store(0, std::memory_order_relaxed);
    report = {};
    attach(true);
    {
        u64 program = 0;
        svcGetInfo(&program, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
        OVERLAY_BOOT_NOTE("saltynx (start, %016llX): %s at 0x%lX, port 0x%X, %d tries, sessions %lld/%lld, limit raised 0x%X%s 0x%X",
            static_cast<unsigned long long>(program), block ? "FPS block" : "no FPS block", report.offset, report.port_rc, report.passes,
            static_cast<long long>(report.sessions), static_cast<long long>(report.session_limit), static_cast<unsigned>(report.raise_rc),
            report.released_sm ? ", sm let go, back" : ", sm kept", report.sm_rc);
    }
    if (!block && report.not_installed)
        return;
    stopping.store(false, std::memory_order_relaxed);
    ueventCreate(&wake, true);
    if (R_SUCCEEDED(threadCreate(&publisher, run, nullptr, nullptr, 0x8000, 0x3B, -2))) {
        if (R_SUCCEEDED(threadStart(&publisher)))
            running = true;
        else
            threadClose(&publisher);
    }
    if (!running) {
        set_block(nullptr);
        if (page) { shmemClose(&shared); page = nullptr; }
    }
}

void stop() {
    if (!running)
        return;
    // (The page stays mapped: a game frame may still mark the block as this
    // stops, and the process's end unmaps it.)
    frame_block.store(nullptr, std::memory_order_release);
    stopping.store(true, std::memory_order_release);
    ueventSignal(&wake);
    threadWaitForExit(&publisher);
    threadClose(&publisher);
    block = nullptr;
    running = false;
}

void frame(uint32_t width, uint32_t height, uint8_t api, uint32_t count) {
    const uint32_t frames = std::max(count, 1u);
    const auto now = armGetSystemTick();
    const auto previous = previous_tick.exchange(now, std::memory_order_relaxed);
    const auto index = frame_count.fetch_add(frames, std::memory_order_acq_rel);
    if (previous && now > previous) {
        const uint64_t delta = now - previous;
        const uint32_t per_frame = static_cast<uint32_t>(std::clamp<uint64_t>(delta / frames, 1u, UINT32_MAX));
        for (uint32_t i = 0; i < frames; ++i)
            frame_ticks[(index + i) % frame_ticks.size()].store(per_frame, std::memory_order_relaxed);
    }
    resolution.store(std::min(width, 65535u) | (std::min(height, 65535u) << 16), std::memory_order_relaxed);
    graphics_api.store(api, std::memory_order_relaxed);
    // Every frame marks the block active, as NX-FPS does: the overlay shows the
    // FPS only if it comes back within 100 ms of clearing it, which the
    // publisher thread alone may miss while a game keeps the cores busy.
    if (volatile FpsBlock *b = frame_block.load(std::memory_order_acquire); b && b->magic == magic) {
        if (!b->active && overlay_reads.fetch_add(1, std::memory_order_relaxed) < 10) {
            LOG_INFO("SaltyNX: an overlay is reading the FPS block (frame {})", index);
            OVERLAY_BOOT_NOTE("saltynx: an overlay is reading the FPS block (frame %llu)", static_cast<unsigned long long>(index));
        }
        b->active = true;
    }
    if (!first_frame_logged.exchange(true, std::memory_order_relaxed)) {
        LOG_INFO("SaltyNX: first game frame {}x{} (api {})", width, height, api);
        log_report("at start");
    }
}
} // namespace switch_overlay
#elif defined(__SWITCH2__)
#include <nx2_fps.h>

namespace switch_overlay {
void start() {}

void stop() {
    nx2FpsStop();
}

void frame(uint32_t width, uint32_t height, uint8_t, uint32_t count) {
    nx2FpsSetResolution(width, height, width, height);
    nx2FpsFrame(count);
}
} // namespace switch_overlay
#endif
