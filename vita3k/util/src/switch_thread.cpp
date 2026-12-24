// Vita3K emulator project
// Copyright (C) 2025 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

#include <util/switch_thread.h>

#ifdef __SWITCH__

#include <switch.h>
#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif

#include <util/log.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>


namespace {

std::mutex s_cpu_boost_mutex;
unsigned s_cpu_boost_holders = 0;

constexpr int32_t IDEAL_CORE_DONT_CARE = -1;
#ifdef __SWITCH2__
// The Switch 2 gives the process six application cores (mask 0x3F), none of
// them the OS's. The last one plays the Switch's core 3: the hardware threads
// (audio, vblank, display) run there above the guest band, rendering below
// them, and the guest gets the other five.
uint32_t all_core_mask() {
    return static_cast<uint32_t>(nx2CoreMask());
}
int32_t helper_core() {
    return nx2CoreAt(static_cast<unsigned>(nx2CoreCount() - 1));
}
uint32_t helper_core_mask() {
    const int32_t core = helper_core();
    return core >= 0 ? (1u << core) : 0u;
}
uint32_t app_core_mask() {
    const uint32_t mask = all_core_mask() & ~helper_core_mask();
    return mask ? mask : all_core_mask();
}
#define APP_CORE_MASK app_core_mask()
#define HELPER_CORE_MASK helper_core_mask()
#define HELPER_CORE helper_core()
// Background workers stay off the helper core, which the render thread shares
// with the hardware threads.
#define WORKER_CORE_MASK app_core_mask()
#else
constexpr uint32_t APP_CORE_MASK = 0b0111u;
constexpr uint32_t ALL_CORE_MASK = 0b1111u;
constexpr uint32_t HELPER_CORE_MASK = 0b1000u;
constexpr int32_t HELPER_CORE = 3;
constexpr uint32_t WORKER_CORE_MASK = ALL_CORE_MASK;
#endif

// Vita user priorities run 64 (highest) to 191 (lowest); Horizon runs 0 to 63 the
// same way round. Guest threads map into a band that preserves the game's own
// ordering while staying below the emulator's latency-critical helpers.
constexpr int32_t GUEST_PRIORITY_HIGHEST = 45;
constexpr int32_t GUEST_PRIORITY_LOWEST = 56;
constexpr int32_t VITA_PRIORITY_HIGHEST = 64;
constexpr int32_t VITA_PRIORITY_LOWEST = 191;

#ifdef __SWITCH2__
// The lowest priority the process may use: kaiHEN's host title refuses 63.
int32_t background_priority() {
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_PriorityMask, CUR_PROCESS_HANDLE, 0)) && mask != 0)
        return 63 - __builtin_clzll(mask);
    return 63;
}
#define BACKGROUND_PRIORITY background_priority()
#else
// Core 3 uses priority 63 for preemptive multithreading (cores 0..2 use 59).
// Workers allowed on every core must use the lower class so they cannot starve
// Horizon when the scheduler places them on core 3.
constexpr int32_t BACKGROUND_PRIORITY = 63;
#endif
// The lowest the app cores accept (the NPDM range ends there), still below the guest band.
constexpr int32_t APP_BACKGROUND_PRIORITY = 59;

} // namespace

namespace {

struct PerfThread {
    std::string name;
    Handle handle;
    uint64_t last_ticks;
};

std::mutex g_perf_mutex;
std::vector<PerfThread> g_perf_threads;
struct PerfWindowEntry {
    uint64_t ticks;
    Handle handle;
    std::string name;
};
// The last report's threads, busiest first.
std::vector<PerfWindowEntry> g_perf_last_window;

bool thread_ticks(Handle handle, uint64_t &ticks) {
    u64 value = 0;
    if (R_FAILED(svcGetInfo(&value, InfoType_ThreadTickCount, handle, UINT64_MAX)))
        return false;
    ticks = value;
    return true;
}

} // namespace

void switch_perf_register(const char *name) {
    const Handle handle = threadGetCurHandle();
    uint64_t ticks = 0;
    if (!thread_ticks(handle, ticks))
        return;
    const std::lock_guard<std::mutex> lock(g_perf_mutex);
    for (PerfThread &thread : g_perf_threads) {
        if (thread.handle == handle) {
            thread.name = name;
            return;
        }
    }
    g_perf_threads.push_back({ name, handle, ticks });
}

void switch_perf_unregister() {
    const Handle handle = threadGetCurHandle();
    const std::lock_guard<std::mutex> lock(g_perf_mutex);
    std::erase_if(g_perf_threads, [handle](const PerfThread &thread) { return thread.handle == handle; });
}

std::string switch_perf_thread_report(const uint64_t window_ticks, const size_t max_items, uint64_t *listed_ticks) {
    std::vector<std::pair<uint64_t, std::string>> used;
    {
        const std::lock_guard<std::mutex> lock(g_perf_mutex);
        g_perf_last_window.clear();
        std::erase_if(g_perf_threads, [&used](PerfThread &thread) {
            uint64_t ticks = 0;
            if (!thread_ticks(thread.handle, ticks))
                return true;
            const uint64_t delta = ticks >= thread.last_ticks ? ticks - thread.last_ticks : 0;
            used.emplace_back(delta, thread.name);
            thread.last_ticks = ticks;
            g_perf_last_window.push_back({ delta, thread.handle, thread.name });
            return false;
        });
        std::sort(g_perf_last_window.begin(), g_perf_last_window.end(),
            [](const PerfWindowEntry &a, const PerfWindowEntry &b) { return a.ticks > b.ticks; });
    }
    std::sort(used.begin(), used.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    const auto percent = [window_ticks](uint64_t ticks) {
        return window_ticks ? static_cast<unsigned>((ticks * 100 + window_ticks / 2) / window_ticks) : 0u;
    };
    std::string report;
    uint64_t total = 0, others = 0;
    for (size_t i = 0; i < used.size(); i++) {
        total += used[i].first;
        if (i >= max_items) {
            others += used[i].first;
            continue;
        }
        if (!report.empty())
            report += ", ";
        report += fmt::format("{} {}%", used[i].second, percent(used[i].first));
    }
    if (others)
        report += fmt::format(", others {}%", percent(others));
    if (listed_ticks)
        *listed_ticks = total;
    return report;
}

namespace {

// Open addressing on (thread, nid); a slot's key is never cleared, so a key
// seen once keeps its slot and only its count resets.
struct ImportSlot {
    std::atomic<uint64_t> key{ 0 };
    std::atomic<uint32_t> count{ 0 };
};
constexpr size_t IMPORT_SLOTS = 4096;
constexpr size_t IMPORT_PROBES = 64;
ImportSlot g_import_slots[IMPORT_SLOTS];

} // namespace

// --- Frame timeline (switch_trace) ------------------------------------------

namespace {
struct TraceEntry {
    uint64_t tick;
    uint32_t thread; // libnx handle of the thread
    uint16_t event;
    uint32_t arg;
};
// A ring (a power of two): it keeps the last few seconds, so a slow stretch can be
// written out after it is noticed, with what led up to it.
constexpr uint32_t TRACE_CAPACITY = 131072;
// What switch_trace_end writes: the last seconds of the ring.
constexpr uint64_t TRACE_WRITE_SECONDS = 4;
std::atomic<bool> g_trace_on{ false };
std::atomic<uint32_t> g_trace_next{ 0 };
TraceEntry *g_trace = nullptr;
uint64_t g_trace_start = 0;

constexpr const char *TRACE_NAMES[] = {
    "game-queue-full+", "game-queue-full-", "display-add+", "display-add-",
    "display-sync+", "display-sync-", "display-callback+", "display-callback-",
    "vblank-wait+", "vblank-wait-", "render-idle+", "render-idle-",
    "render-sync+", "render-sync-", "render-list+", "render-list-",
    "new-frame-wait+", "new-frame-wait-", "scene-submit", "acquire+", "acquire-",
    "present+", "present-", "gpu-frame-busy-us", "gpu-frame-span-us", "gpu-idle-before-us",
    "frame-done", "notify", "sync-signal", "gpu-scene", "surface-sync", "surface-sync-skip",
    "post-sync+", "post-sync-", "buffer-sync+", "buffer-sync-"
};
static_assert(std::size(TRACE_NAMES) == static_cast<size_t>(SwitchTrace::Count));
} // namespace

void switch_trace(const SwitchTrace event, const uint32_t arg) {
    if (!g_trace_on.load(std::memory_order_relaxed))
        return;
    const uint32_t index = g_trace_next.fetch_add(1, std::memory_order_relaxed) & (TRACE_CAPACITY - 1);
    g_trace[index] = { armGetSystemTick(), static_cast<uint32_t>(threadGetCurHandle()), static_cast<uint16_t>(event), arg };
}

void switch_trace_begin() {
    if (!g_trace) {
        g_trace = static_cast<TraceEntry *>(malloc(sizeof(TraceEntry) * TRACE_CAPACITY));
        if (!g_trace)
            return;
    }
    g_trace_next.store(0, std::memory_order_relaxed);
    g_trace_start = armGetSystemTick();
    g_trace_on.store(true, std::memory_order_release);
}

bool switch_trace_end(const char *path, const char *title) {
    if (!g_trace_on.exchange(false, std::memory_order_acq_rel))
        return false;
    // Writers that loaded the flag just before it cleared finish their entry.
    svcSleepThread(1000000);
    const uint32_t written = g_trace_next.load(std::memory_order_relaxed);
    const uint32_t count = std::min(written, TRACE_CAPACITY);
    std::vector<std::pair<uint32_t, std::string>> names;
    {
        const std::lock_guard<std::mutex> lock(g_perf_mutex);
        for (const PerfThread &thread : g_perf_threads)
            names.emplace_back(static_cast<uint32_t>(thread.handle), thread.name);
    }
    FILE *f = fopen(path, "w");
    if (!f)
        return false;
    std::sort(g_trace, g_trace + count, [](const TraceEntry &a, const TraceEntry &b) { return a.tick < b.tick; });
    const uint64_t freq = armGetSystemTickFreq();
    // Only the last seconds (the ring may hold more), timed from the first one written.
    uint32_t first = 0;
    if (count > 0) {
        const uint64_t from = g_trace[count - 1].tick > TRACE_WRITE_SECONDS * freq ? g_trace[count - 1].tick - TRACE_WRITE_SECONDS * freq : 0;
        while (first < count && g_trace[first].tick < from)
            first++;
        g_trace_start = std::max(g_trace_start, g_trace[first < count ? first : 0].tick);
    }
    fprintf(f, "# Vita3K frame timeline: %s, %u events (the last %llu s)%s\n# time_us thread event arg\n", title, count - first,
        static_cast<unsigned long long>(TRACE_WRITE_SECONDS), written > TRACE_CAPACITY ? ", earlier ones overwritten" : "");
    for (uint32_t i = first; i < count; i++) {
        const TraceEntry &entry = g_trace[i];
        const char *name = "?";
        for (const auto &[handle, thread_name] : names)
            if (handle == entry.thread) {
                name = thread_name.c_str();
                break;
            }
        const uint64_t us = entry.tick > g_trace_start ? (entry.tick - g_trace_start) * 1000000 / freq : 0;
        fprintf(f, "%llu %s %s %u\n", static_cast<unsigned long long>(us), name,
            entry.event < std::size(TRACE_NAMES) ? TRACE_NAMES[entry.event] : "?", entry.arg);
    }
    fclose(f);
    return true;
}

bool switch_fast_imports_enabled = true;
int switch_display_vblanks = 1;
static std::atomic<uint64_t> g_fast_imports{ 0 };

// Draw-heavy games make hundreds of thousands of imports a second, so the
// counters batch per thread and the per-import table is sampled.
constexpr uint32_t FAST_IMPORT_BATCH = 64;
constexpr uint32_t IMPORT_SAMPLE_EVERY = 16;

void switch_perf_count_fast_import() {
    thread_local uint32_t pending = 0;
    if (++pending == FAST_IMPORT_BATCH) {
        g_fast_imports.fetch_add(FAST_IMPORT_BATCH, std::memory_order_relaxed);
        pending = 0;
    }
}

uint64_t switch_perf_take_fast_imports() {
    return g_fast_imports.exchange(0, std::memory_order_relaxed);
}

void switch_perf_count_import(const uint32_t nid, const int32_t thread_id) {
    thread_local uint32_t calls = 0;
    if (++calls % IMPORT_SAMPLE_EVERY)
        return;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(thread_id)) << 32) | nid;
    if (!key)
        return;
    size_t index = static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 52) % IMPORT_SLOTS;
    for (size_t probe = 0; probe < IMPORT_PROBES; probe++, index = (index + 1) % IMPORT_SLOTS) {
        ImportSlot &slot = g_import_slots[index];
        uint64_t current = slot.key.load(std::memory_order_relaxed);
        if (current == 0 && slot.key.compare_exchange_strong(current, key, std::memory_order_relaxed))
            current = key;
        if (current == key) {
            slot.count.fetch_add(IMPORT_SAMPLE_EVERY, std::memory_order_relaxed);
            return;
        }
    }
}

std::vector<SwitchImportCount> switch_perf_take_import_counts() {
    std::vector<SwitchImportCount> counts;
    for (ImportSlot &slot : g_import_slots) {
        const uint64_t key = slot.key.load(std::memory_order_relaxed);
        if (!key)
            continue;
        if (const uint32_t count = slot.count.exchange(0, std::memory_order_relaxed))
            counts.push_back({ static_cast<uint32_t>(key), static_cast<int32_t>(key >> 32), count });
    }
    return counts;
}

bool switch_perf_busiest_thread(uint32_t &handle, std::string &name, uint64_t &ticks, uint32_t exclude) {
    const std::lock_guard<std::mutex> lock(g_perf_mutex);
    for (const PerfWindowEntry &entry : g_perf_last_window) {
        if (entry.handle == exclude || !entry.ticks)
            continue;
        handle = entry.handle;
        name = entry.name;
        ticks = entry.ticks;
        return true;
    }
    return false;
}

bool switch_perf_find_thread(const char *name, uint32_t &handle) {
    const std::lock_guard<std::mutex> lock(g_perf_mutex);
    for (const PerfThread &thread : g_perf_threads) {
        if (thread.name == name) {
            handle = thread.handle;
            return true;
        }
    }
    return false;
}

void switch_pin_to_app_cores(const char *what) {
    switch_perf_register(what);
    Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, IDEAL_CORE_DONT_CARE, APP_CORE_MASK);
    if (R_SUCCEEDED(rc))
        return;

    rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, __builtin_ctz(APP_CORE_MASK), APP_CORE_MASK);
#ifdef __SWITCH2__
    if (R_FAILED(rc))
        LOG_WARN("Could not restrict {} to the application cores 0x{:X} (rc=0x{:X})", what, APP_CORE_MASK, rc);
#else
    if (R_FAILED(rc))
        LOG_WARN("Could not restrict {} to cores 0/1/2 (rc=0x{:X}); it may run on the OS-reserved core 3", what, rc);
#endif
}


bool switch_pin_to_helper_core(const char *what, const int32_t helper_priority) {
    switch_perf_register(what);
    // Only a build whose NPDM asks for the fourth core may run there; the call
    // simply fails otherwise. Horizon never preempts between equal priorities,
    // so every core-3 tenant carries a distinct one, ordered by how long it runs
    // per wakeup: audio 43, vblank 44, Vulkan wait 45, GXM display 46, render
    // 47. The priority is applied only once the pin succeeded - on the app cores
    // these would outrank the guest itself.
    if (HELPER_CORE >= 0 && R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, HELPER_CORE, HELPER_CORE_MASK))) {
        const int32_t lowest = BACKGROUND_PRIORITY;
        const int32_t priority = helper_priority > lowest ? lowest : helper_priority;
        if (R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, priority)))
            LOG_INFO("[switch] {} runs on the helper core at priority {}", what, priority);
        else
            LOG_INFO("[switch] {} runs on the helper core", what);
        return true;
    }

    // Core 3 unavailable (applet launch): the tick still has to outrank the
    // guest band, or a busy game starves audio and vblank outright under
    // strict priority on the app cores.
    switch_pin_to_app_cores(what);
    if (R_FAILED(svcSetThreadPriority(CUR_THREAD_HANDLE, GUEST_PRIORITY_HIGHEST - 1)))
        LOG_WARN("Could not raise {} above the guest band", what);
    return false;
}

void switch_apply_guest_thread_affinity(const int32_t affinity_mask) {
    // SCE_KERNEL_CPU_MASK_USER_ALL, kept local so this file needs no guest headers.
    constexpr int32_t VITA_USER_CORE_ALL = 0x70000;
    constexpr int32_t VITA_USER_CORE_SHIFT = 16;

    // The Vita's fourth core (CapUnlocker's): any application core, so a thread
    // allowed there is not restricted at all.
    constexpr int32_t VITA_CORE_3 = 0x80000;
    const int32_t requested = affinity_mask & VITA_USER_CORE_ALL;
    if (requested == 0 || requested == VITA_USER_CORE_ALL || (affinity_mask & VITA_CORE_3))
        return;

#ifdef __SWITCH2__
    // Vita user core n runs on the n-th application core.
    uint32_t host_mask = 0;
    for (unsigned core = 0; core < 3; ++core) {
        if (requested & (1 << (VITA_USER_CORE_SHIFT + core))) {
            const int host_core = nx2CoreAt(core);
            if (host_core >= 0)
                host_mask |= 1u << host_core;
        }
    }
    if (host_mask == 0)
        return;
#else
    const uint32_t host_mask = static_cast<uint32_t>(requested) >> VITA_USER_CORE_SHIFT;
#endif
    const int32_t ideal_core = __builtin_ctz(host_mask);
    if (R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, ideal_core, host_mask)))
        LOG_INFO("[switch] guest thread restricted to core mask 0b{:03b} at the game's request", host_mask);
    else
        LOG_WARN("Could not restrict a guest thread to core mask 0b{:03b}", host_mask);
}

int switch_mapped_guest_priority(int vita_priority) {
    if (vita_priority < VITA_PRIORITY_HIGHEST || vita_priority > VITA_PRIORITY_LOWEST)
        return -1;

    constexpr int32_t vita_span = VITA_PRIORITY_LOWEST - VITA_PRIORITY_HIGHEST;
    constexpr int32_t host_span = GUEST_PRIORITY_LOWEST - GUEST_PRIORITY_HIGHEST;
    return GUEST_PRIORITY_HIGHEST
        + ((vita_priority - VITA_PRIORITY_HIGHEST) * host_span + vita_span / 2) / vita_span;
}

void switch_pin_to_hardware_priority(const char *what, const int32_t helper_priority) {
    // These threads stand in for hardware the guest waits on, which never
    // competed for a core on the Vita. Prefer the helper core so their cycles
    // stop costing the guest one of its three.
    if (switch_pin_to_helper_core(what, helper_priority))
        return;

    // Core 3 unavailable (applet launch): fall back to the app cores, raised
    // above the guest band so busy guest threads cannot starve them.
    const int32_t priority = GUEST_PRIORITY_HIGHEST - 1;
    if (R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, priority)))
        LOG_INFO("[switch] {} raised to priority {}", what, priority);
    else
        LOG_WARN("Could not raise {} above the guest band", what);
}

void switch_pin_above_guest(const char *what) {
    switch_pin_to_app_cores(what);
    const int32_t priority = GUEST_PRIORITY_HIGHEST - 1;
    if (R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, priority)))
        LOG_INFO("[switch] {} runs on the app cores at priority {}", what, priority);
    else
        LOG_WARN("Could not raise {} above the guest band", what);
}

void switch_allow_helper_core(const char *what) {
    // Permits the helper core without moving the thread there: the scheduler
    // uses core 3's idle time, but the tenants above always preempt it.
    if (R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, IDEAL_CORE_DONT_CARE, WORKER_CORE_MASK)))
        switch_pin_to_app_cores(what);

    // libnx gives a new thread the priority of its creator, so without this a
    // burst of workers inherits whatever the main thread happens to sit at.
    s32 inherited = 0;
    svcGetThreadPriority(&inherited, CUR_THREAD_HANDLE);
    if (R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, BACKGROUND_PRIORITY)))
        LOG_INFO("[switch] {} may use any core, at background priority {} (inherited {})", what,
            BACKGROUND_PRIORITY, inherited);
    else if (R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, APP_BACKGROUND_PRIORITY)))
        LOG_INFO("[switch] {} stays on the app cores, at background priority {} (inherited {})", what,
            APP_BACKGROUND_PRIORITY, inherited);
    else
        LOG_WARN("Could not lower {} to background priority", what);
}

void switch_use_background_storage() {
    fsSetPriority(FsPriority_Background);
}



void switch_apply_guest_thread_priority(int vita_priority) {
    const int32_t priority = switch_mapped_guest_priority(vita_priority);
    if (priority < 0)
        return; // not a user priority; leave the thread where hbloader put it

    const Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, static_cast<u32>(priority));
    if (R_FAILED(rc))
        LOG_WARN("Could not set guest thread priority {} (rc=0x{:X})", priority, rc);
}

SwitchCpuBoost::SwitchCpuBoost(const char *what) {
    const std::lock_guard lock(s_cpu_boost_mutex);
    const Result rc = s_cpu_boost_holders == 0 ? appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad) : 0;
    m_held = R_SUCCEEDED(rc);
    if (m_held) {
        ++s_cpu_boost_holders;
        LOG_INFO("[switch] CPU boost held for {}", what);
    } else {
        LOG_WARN("Could not boost the CPU for {} (rc=0x{:X})", what, rc);
    }
}

SwitchCpuBoost::~SwitchCpuBoost() {
    if (!m_held)
        return;

    const std::lock_guard lock(s_cpu_boost_mutex);
    if (--s_cpu_boost_holders == 0) {
        const Result rc = appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        if (R_FAILED(rc))
            LOG_WARN("Could not restore normal CPU mode (rc=0x{:X})", rc);
    }
}

SwitchBackgroundWork::SwitchBackgroundWork() {
#ifndef __SWITCH2__
    s32 priority = 0;
    if (svcGetCurrentProcessorNumber() == HELPER_CORE && R_SUCCEEDED(svcGetThreadPriority(&priority, CUR_THREAD_HANDLE))
        && R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, BACKGROUND_PRIORITY)))
        m_priority = priority;
#endif
}

SwitchBackgroundWork::~SwitchBackgroundWork() {
    if (m_priority >= 0)
        svcSetThreadPriority(CUR_THREAD_HANDLE, m_priority);
}

#endif
