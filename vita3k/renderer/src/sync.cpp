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

#include <chrono>
#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/state.h>
#include <renderer/vulkan/functions.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>
#ifdef __SWITCH__
#include <renderer/deko3d/functions.h>
#include <renderer/deko3d/state.h>
#endif

#include <renderer/functions.h>
#include <util/switch_thread.h>
#include <util/tracy.h>

namespace renderer {
static void wait_for_submitted_work(State &state) {
    if (state.render_abort.load(std::memory_order_relaxed))
        return;

    if (state.current_backend == Backend::OpenGL) {
        glFinish();
        return;
    }

    if (state.current_backend != Backend::Vulkan || state.features.enable_memory_mapping)
        return;

    auto &vk_state = static_cast<vulkan::VKState &>(state);
    // Only the render thread may wait here, since it also resets these fences.
    for (const auto &frame : vk_state.frames) {
        if (frame.rendered_fences.empty())
            continue;

        while (!state.render_abort.load(std::memory_order_relaxed)
            && !vk_state.device_lost.load(std::memory_order_acquire)) {
            vk::Result result;
            try {
                result = vk_state.device.waitForFences(frame.rendered_fences, VK_TRUE, 100'000'000ULL);
            } catch (const vk::SystemError &) {
                result = vk::Result::eErrorDeviceLost;
            }
            if (result == vk::Result::eSuccess)
                break;
            if (result == vk::Result::eTimeout)
                continue;

            LOG_CRITICAL("Could not wait for Vulkan completion: {}", vk::to_string(result));
            vk_state.device_lost.store(true, std::memory_order_release);
            return;
        }
    }
}

COMMAND(handle_nop) {
    TRACY_FUNC_COMMANDS(handle_nop);
    int code_to_finish = helper.pop<int>();
    if (helper.pop<bool>())
        wait_for_submitted_work(renderer);

    // An aborted waiter may already have released its status storage.
    const std::lock_guard<std::mutex> lock(renderer.command_finish_one_mutex);
    if (!renderer.render_abort.load(std::memory_order_relaxed))
        helper.complete(code_to_finish);
    renderer.command_finish_one.notify_all();
}

COMMAND(handle_signal_sync_object) {
    TRACY_FUNC_COMMANDS(handle_signal_sync_object);
    SceGxmSyncObject *sync = helper.pop<Ptr<SceGxmSyncObject>>().get(mem);
    const uint32_t timestamp = helper.pop<uint32_t>();

    // The guest can destroy the object after its last signal, so that one must not overtake the others.
    bool in_order = (features.enable_memory_mapping && config.current_config.high_accuracy) || renderer.completions.has_signal(sync);
#ifndef __SWITCH__
    // The work that waits for the sync object may read what the queued work writes. The Switch does not wait for it: each
    // frame would only start once the GPU is done with the last one.
    in_order = in_order || renderer.completions.overlaps(0, UINT32_MAX);
#endif
    if (in_order) {
        renderer.completions.push(SyncObjectSignal{ sync, timestamp });
    } else {
        renderer::subject_done(sync, timestamp);
    }
}

COMMAND(handle_wait_sync_object) {
    TRACY_FUNC_COMMANDS(handle_wait_sync_object);
    SceGxmSyncObject *sync = helper.pop<Ptr<SceGxmSyncObject>>().get(mem);
    const uint32_t timestamp = helper.pop<uint32_t>();

    // The thread that signals it may wait for a CPU read first
    const int32_t wait_micros = renderer.completions.has_thread() ? 2000 : 500;
    while (renderer::wishlist(sync, timestamp, wait_micros) == SyncWaitResult::TimedOut) {
#ifdef __SWITCH__
        // The list was only taken once the object was ready (is_cmd_ready)
        if (renderer.render_abort.load(std::memory_order_relaxed))
            break;
#endif
        run_cpu_reads(renderer);
        renderer.completions.run(renderer, mem, true);
    }
}

COMMAND(handle_notification) {
    TRACY_FUNC_COMMANDS(handle_notification);
    SceGxmNotification notif = helper.pop<SceGxmNotification>();

    // Earlier work, such as a transfer that waits for a surface, must not be overtaken. Without any, there is no need to
    // wait for the scenes the GPU still draws.
    if (renderer.completions.has_writes() || renderer.completions.has_notification(notif.address.address())) {
        renderer.completions.push(NotificationSignal{ {}, notif });
        renderer.completions.run(renderer, mem, false);
    } else {
        signal_notifications(renderer, mem, {}, notif);
    }
}

COMMAND(handle_set_screen_filter) {
    TRACY_FUNC_COMMANDS(handle_set_screen_filter);
    std::unique_ptr<std::string> filter(helper.pop<std::string *>());

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        dynamic_cast<gl::GLState &>(renderer).set_screen_filter(*filter);
        break;

    case Backend::Vulkan:
        dynamic_cast<vulkan::VKState &>(renderer).screen_renderer.set_filter(*filter);
        break;

    case Backend::Deko3D:
        renderer.set_screen_filter(*filter);
        break;
    }
}

COMMAND(new_frame) {
    TRACY_FUNC_COMMANDS(new_frame);
    renderer::Context *active_context = helper.pop<renderer::Context *>();
    const uint64_t frame_id = helper.pop<uint64_t>();
    if (renderer.completions.has_thread())
        renderer.completions.push(HostWork{ [&renderer, frame_id]() {
            renderer.mark_display_frame_done(frame_id);
            switch_trace(SwitchTrace::FrameDone, static_cast<uint32_t>(frame_id));
        } });
    else
        renderer.mark_display_frame_done(frame_id);
    if (renderer.current_backend == Backend::Vulkan) {
        if (active_context) {
            vulkan::new_frame(*reinterpret_cast<vulkan::VKContext *>(active_context));
        }
#ifdef __SWITCH__
    } else if (renderer.current_backend == Backend::Deko3D) {
        if (active_context)
            deko3d::new_frame(*static_cast<deko3d::DKContext *>(active_context));
#endif
    }
    renderer.mark_consumed_display_frame(frame_id);
}

// Client side function
void finish(State &state, Context *context, bool wait_for_gpu) {
    // Add NOP then wait for it
    renderer::send_single_command(state, context, renderer::CommandOpcode::Nop, true, 1, wait_for_gpu);

    // unblock game threads if shutting down
    if (state.render_abort.load(std::memory_order_relaxed))
        return;

    state.completions.finish();
}

int wait_for_status(State &state, int *status, int signal, bool wake_on_equal) {
    std::unique_lock<std::mutex> lock(state.command_finish_one_mutex);
    const bool wake_on_unequal = !wake_on_equal;
    if ((*status == signal) ^ wake_on_unequal) {
        // Signaled, return
        return *status;
    }

    // unblock threads if shutting down
    state.command_finish_one.wait(lock, [&]() {
        return state.render_abort.load(std::memory_order_relaxed)
            || ((*status == signal) ^ wake_on_unequal);
    });
    return *status;
}

SyncWaitResult wishlist(SceGxmSyncObject *sync_object, const uint32_t timestamp, const int32_t timeout_micros) {
    std::unique_lock<std::mutex> lock(sync_object->lock);
    if (sync_object->timestamp_current < timestamp) {
        const auto &pred = [&]() {
            return sync_object->being_deleted || sync_object->timestamp_current >= timestamp;
        };

        if (timeout_micros == -1) {
            sync_object->cond.wait(lock, pred);
        } else if (!sync_object->cond.wait_for(lock, std::chrono::microseconds(timeout_micros), pred)) {
            return SyncWaitResult::TimedOut;
        }
    }
    if (sync_object->being_deleted)
        return SyncWaitResult::Shutdown;
    return SyncWaitResult::Ready;
}

void subject_done(SceGxmSyncObject *sync_object, const uint32_t timestamp) {
    assert(sync_object->timestamp_ahead >= timestamp);
    {
        std::unique_lock<std::mutex> lock(sync_object->lock);
        sync_object->timestamp_current = std::max(sync_object->timestamp_current.load(), timestamp);
    }
    // maybe notify_one is enough
    sync_object->cond.notify_all();
    signal_gpu_event();
}

static std::mutex gpu_event_mutex;
static std::condition_variable gpu_event_ready;
static uint64_t gpu_event_count = 0;

void signal_gpu_event() {
    {
        const std::lock_guard<std::mutex> lock(gpu_event_mutex);
        gpu_event_count++;
    }
    gpu_event_ready.notify_all();
}

uint64_t wait_gpu_event(const uint64_t seen, const std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(gpu_event_mutex);
    gpu_event_ready.wait_for(lock, timeout, [&]() { return gpu_event_count != seen; });
    return gpu_event_count;
}

#ifdef __SWITCH__
// For the performance log (take_present_stats): command lists submitted, how
// long submitters waited for room, and the most that were queued at once.
std::atomic<uint32_t> g_command_lists{ 0 };
std::atomic<uint64_t> g_submit_wait_us{ 0 };
std::atomic<uint32_t> g_max_queued{ 0 };
#endif

void wait_for_vertices(State &state) {
    const uint64_t submitted = state.submitted_display_frames.load(std::memory_order_relaxed);
    if (submitted < 2)
        return;
    // With memory mapping the GPU reads the vertices itself, otherwise the draws already copied them
    if (state.features.enable_memory_mapping)
        state.wait_for_display_frame(submitted - 1);
    else
        state.wait_for_consumed_display_frame(submitted - 1);
}

void submit_command_list(State &state, renderer::Context *context, CommandList &command_list) {
#ifdef __SWITCH__
    if (context)
        context->clear_emission_dedup();
#endif
    if (context && &command_list == &context->command_list) {
        for (UniformRing &ring : context->uniform_rings)
            ring.submitted = ring.marked;
    }
    command_list.context = context;
#ifdef VITA3K_SWITCH32
    // Room for one and a half frames (half of that with switch-low-latency). Jak 2 has over 40 scenes a frame: with room
    // for 16, the game and the render thread worked in turns.
    const uint32_t lists = ++state.frame_command_lists;
    if (command_list.first && command_list.first->opcode == CommandOpcode::NewFrame) {
        state.frame_command_lists = 0;
        state.command_buffer_queue.set_max_pending(std::max(state.min_pending_lists, lists * state.min_pending_lists * 3 / 32));
    }
#endif
#ifdef __SWITCH__
    const auto start = std::chrono::steady_clock::now();
    switch_trace(SwitchTrace::GameQueueFullBegin);
    state.command_buffer_queue.push(std::move(command_list));
    switch_trace(SwitchTrace::GameQueueFullEnd);
    g_submit_wait_us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                   std::chrono::steady_clock::now() - start)
                                                         .count()),
        std::memory_order_relaxed);
    g_command_lists.fetch_add(1, std::memory_order_relaxed);
    const uint32_t queued = static_cast<uint32_t>(state.command_buffer_queue.size());
    uint32_t most = g_max_queued.load(std::memory_order_relaxed);
    while (queued > most && !g_max_queued.compare_exchange_weak(most, queued, std::memory_order_relaxed)) {
    }
#else
    state.command_buffer_queue.push(std::move(command_list));
#endif
}
} // namespace renderer
