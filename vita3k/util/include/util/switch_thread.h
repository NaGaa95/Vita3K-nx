// Vita3K emulator project
// Copyright (C) 2025 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Do not include <switch.h> here: its Mutex and Semaphore names collide with
// Vita3K kernel types. The implementation owns the libnx dependency.

// A frame timeline: what the threads that make a frame do, millisecond by
// millisecond, for finding where a frame's time goes. While a game draws, the
// performance monitor keeps a ring of the last few seconds (switch_trace_begin)
// and, when a report window runs slow, writes its last seconds to a text file
// (switch_trace_end); while it is off switch_trace costs one relaxed load.
enum class SwitchTrace : uint16_t {
    GameQueueFullBegin, // the game waits for room in the queue to the render thread
    GameQueueFullEnd,
    DisplayAddBegin, // sceGxmDisplayQueueAddEntry (waits while the display queue is full)
    DisplayAddEnd,
    DisplaySyncBegin, // display thread: waiting for the GPU to finish the frame
    DisplaySyncEnd,
    DisplayCallbackBegin, // display thread: the game's flip callback
    DisplayCallbackEnd,
    VblankWaitBegin, // arg: vblanks
    VblankWaitEnd,
    RenderIdleBegin, // render thread: no command list from the game
    RenderIdleEnd,
    RenderSyncBegin, // render thread: next list waits on a sync object (arg timestamp)
    RenderSyncEnd,
    RenderListBegin, // render thread: one command list
    RenderListEnd,
    NewFrameWaitBegin, // render thread: waiting for the GPU to finish frame N-3
    NewFrameWaitEnd,
    SceneSubmit, // arg: recordings so far this frame
    AcquireBegin,
    AcquireEnd,
    PresentBegin,
    PresentEnd,
    GpuFrame, // arg: GPU busy us of the frame that just finished
    GpuSpan, // arg: us from its first scene to its last
    GpuGap, // arg: GPU idle us between the previous frame's last scene and its first
    FrameDone, // wait thread: a frame's fences signalled (arg: frame)
    Notify, // wait thread: wrote a GPU notification for the game
    SyncSignal, // wait thread: signalled a sync object
    GpuScene, // a finished frame's scenes in order: (width / 8) << 24 | (height / 8) << 16 | GPU us
    SurfaceSync, // render thread: a render target written back to guest memory: width << 16 | height copied
    SurfaceSyncSkip, // render thread: a scene end left its target on the GPU (surface-sync-max-pixels): width << 16 | height
    PostSyncBegin, // wait thread: converting a written-back target on the CPU (arg: pixels)
    PostSyncEnd,
    BufferSyncBegin, // wait thread: copying a written-back target into guest memory (arg: KiB)
    BufferSyncEnd,
    Count,
};

#ifdef __SWITCH__
void switch_pin_to_app_cores(const char *what);
// Honour a guest thread's CPU affinity. The Vita's three user cores live in
// bits 16..18 of the mask and map one to one onto the application cores here.
// A game that deliberately pins two threads to one core is relying on them
// never running at the same instant; ignoring that invents concurrency the
// game was never written for. A default or fully open mask changes nothing.
void switch_apply_guest_thread_affinity(int32_t affinity_mask);

// Places a light, periodic, latency-sensitive thread on the core Horizon keeps for
// the OS, when the running NPDM grants it. Never use it for sustained or spinning
// work: starving core 3 hard-locks the console. Falls back to the app cores.
bool switch_pin_to_helper_core(const char *what, int32_t helper_priority);
// Widens a background worker to all four cores so it can absorb the helper
// core's slack, without pinning it there. Its tenants keep a higher priority,
// so this never delays vblank or audio.
void switch_allow_helper_core(const char *what);
// The calling thread's card access waits behind everyone else's, the system's too.
void switch_use_background_storage();
// For emulator threads the guest treats as hardware (render, display queue,
// fence processing). Raises them above the guest priority band so busy guest
// threads cannot starve the very work they are waiting on.
void switch_pin_to_hardware_priority(const char *what, int32_t helper_priority);
// Keeps a sustained hardware stand-in on the app cores, just above the guest
// band: it preempts the guest the moment it wakes, where core 3 would make it
// wait behind every helper and system thread there.
void switch_pin_above_guest(const char *what);
// Applies a guest thread's Vita priority to the calling Horizon thread. Without
// it every guest thread runs at the process default, level with the render and
// audio threads, so a busy game can hold off the 5 ms audio deadline and the
// game's own priority ordering is ignored entirely.
void switch_apply_guest_thread_priority(int vita_priority);
// The Horizon priority a Vita priority maps to, or -1 if it is not a user
// priority. Horizon schedules strictly by priority, so on the three cores the
// guest gets, a spinning thread starves every lower-priority one outright.
int switch_mapped_guest_priority(int vita_priority);

// CPU time per thread, for the periodic performance line in the log. A thread
// registers itself under a name (again to rename itself) and unregisters before
// it exits; a thread that exits without unregistering is dropped when its
// handle stops answering.
void switch_perf_register(const char *name);
void switch_perf_unregister();
// The registered threads' CPU use since the previous call, busiest first, as
// "name 12%" items (at most max_items; the rest summed as "others"), over a
// window of window_ticks system ticks. *listed_ticks gets the ticks they used.
std::string switch_perf_thread_report(uint64_t window_ticks, size_t max_items, uint64_t *listed_ticks);
// The busiest registered thread in the last report other than `exclude` (a
// handle, 0 for none): its handle, name and CPU ticks in that window. False if
// none ran.
bool switch_perf_busiest_thread(uint32_t &handle, std::string &name, uint64_t &ticks, uint32_t exclude = 0);
// A registered thread's handle by name (the first with that name).
bool switch_perf_find_thread(const char *name, uint32_t &handle);
// Import calls per guest thread, for the performance line: counted on every
// call (lock-free) and taken, with the counts reset, by the report.
struct SwitchImportCount {
    uint32_t nid;
    int32_t thread_id;
    uint32_t count;
};
void switch_perf_count_import(uint32_t nid, int32_t thread_id);
std::vector<SwitchImportCount> switch_perf_take_import_counts();
// Imports a native thread ran without returning to its run loop (thread.cpp),
// and whether it may: set from the config before a game starts.
extern bool switch_fast_imports_enabled;
// Vblanks the game last asked to wait per frame (SceDisplay): its fps cap is
// 60 divided by this.
extern int switch_display_vblanks;
void switch_perf_count_fast_import();
uint64_t switch_perf_take_fast_imports();

void switch_trace(SwitchTrace event, uint32_t arg = 0);
void switch_trace_begin();
// Ends the capture and writes it to `path`; false when there was none.
bool switch_trace_end(const char *path, const char *title);

// Holds Horizon's FastLoad boost for a phase that is CPU bound and draws
// nothing. It raises the CPU clock and drops the GPU to its minimum, so it must
// never cover a phase that renders the game. Several can hold it at once.
class SwitchCpuBoost {
public:
    explicit SwitchCpuBoost(const char *what);
    ~SwitchCpuBoost();
    SwitchCpuBoost(const SwitchCpuBoost &) = delete;
    SwitchCpuBoost &operator=(const SwitchCpuBoost &) = delete;
#ifdef __SWITCH2__
    bool is_active() const { return m_held; }
#endif

private:
    bool m_held = false;
};

// Puts the calling thread behind the system's threads while it does work that takes
// milliseconds on the helper core. On the app cores and on the Switch 2, whose helper
// core has no system threads, it changes nothing.
class SwitchBackgroundWork {
public:
    SwitchBackgroundWork();
    ~SwitchBackgroundWork();
    SwitchBackgroundWork(const SwitchBackgroundWork &) = delete;
    SwitchBackgroundWork &operator=(const SwitchBackgroundWork &) = delete;

private:
    int32_t m_priority = -1;
};
#else
inline void switch_pin_to_app_cores(const char *) {}
inline void switch_apply_guest_thread_affinity(int32_t) {}
inline bool switch_pin_to_helper_core(const char *, int32_t) { return false; }
inline void switch_allow_helper_core(const char *) {}
inline void switch_use_background_storage() {}
inline void switch_pin_to_hardware_priority(const char *, int32_t) {}
inline void switch_pin_above_guest(const char *) {}
inline void switch_apply_guest_thread_priority(int) {}
inline int switch_mapped_guest_priority(int) { return -1; }
inline void switch_perf_register(const char *) {}
inline void switch_perf_unregister() {}
inline void switch_perf_count_import(uint32_t, int32_t) {}
inline void switch_trace(SwitchTrace, uint32_t = 0) {}

class SwitchCpuBoost {
public:
    explicit SwitchCpuBoost(const char *) {}
};

class SwitchBackgroundWork {
public:
    SwitchBackgroundWork() {}
};
#endif
