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

#include <renderer/deko3d/functions.h>
#include <renderer/deko3d/state.h>

#include <mem/functions.h>
#include <renderer/functions.h>
#include <util/log.h>
#include <util/overloaded.h>
#include <util/switch_thread.h>

#include <switch.h>

#include <future>

namespace renderer::deko3d {

constexpr uint32_t COMMAND_BLOCK_CHUNKS = 128;
// a closing session does not stay in a wait longer than this
constexpr int64_t WAIT_SLICE_NS = 100'000'000;

bool DKState::queue_usable() {
    if (device_lost.load(std::memory_order_acquire))
        return false;
    if (!dkQueueIsInErrorState(queue))
        return true;
    if (!device_lost.exchange(true, std::memory_order_acq_rel))
        LOG_CRITICAL("The queue is in an error state");
    return false;
}

bool DKState::add_command_memory(DkCmdBuf list, size_t min_size) {
    if (min_size > COMMAND_CHUNK_SIZE - COMMAND_CHUNK_SLACK) {
        LOG_CRITICAL("A command of {} bytes does not fit in a chunk of command memory", min_size);
        return false;
    }

    if (free_command_chunks.empty())
        collect_submissions(false);

    if (free_command_chunks.empty()) {
        Block block;
        if (!block.create(device, COMMAND_BLOCK_CHUNKS * COMMAND_CHUNK_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
            // wait for a chunk of the work in flight
            while (free_command_chunks.empty() && collect_submissions(true)) {
            }
            if (free_command_chunks.empty())
                return false;
        } else {
            const uint32_t block_index = static_cast<uint32_t>(command_blocks.size());
            command_blocks.push_back(block);
            for (uint32_t chunk = COMMAND_BLOCK_CHUNKS; chunk > 0; chunk--)
                free_command_chunks.emplace_back(block_index, (chunk - 1) * COMMAND_CHUNK_SIZE);
        }
    }

    const auto [block_index, offset] = free_command_chunks.back();
    free_command_chunks.pop_back();
    dkCmdBufAddMemory(list, command_blocks[block_index].handle, offset, COMMAND_CHUNK_SIZE - COMMAND_CHUNK_SLACK);
    if (list == pre_cmd) {
        // the old chunk goes with the submission that has its commands
        if (has_pre_chunk)
            current_submission().command_chunks.push_back(pre_chunk);
        pre_chunk = { block_index, offset };
        has_pre_chunk = true;
    } else {
        current_submission().command_chunks.emplace_back(block_index, offset);
    }
    return true;
}

void DKState::add_command_memory_callback(void *user_data, DkCmdBuf list, size_t min_size) {
    static_cast<DKState *>(user_data)->add_command_memory(list, min_size);
}

void DKState::begin_commands() {
    dkCmdBufClear(cmd);
    add_command_memory(cmd, 0);
    order = {};
    queue_state_generation++;

    bind_descriptor_tables();
}

void DKState::bind_descriptor_tables() {
    // the CPU writes the tables as images and samplers come and go
    dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Descriptors);
    dkCmdBufBindImageDescriptorSet(cmd, image_descriptors.gpu, IMAGE_DESCRIPTOR_COUNT);
    dkCmdBufBindSamplerDescriptorSet(cmd, sampler_descriptors.gpu, SAMPLER_DESCRIPTOR_COUNT);
}

void DKState::finish_lists() {
    // the draws read what the transfers wrote
    if (pre_order.transfer_pending != Transfer::None) {
#ifdef __SWITCH2__
        full_barrier(pre_cmd, pre_order);
#else
        dkCmdBufBarrier(pre_cmd, DkBarrier_None, DkInvalidateFlags_Image);
#endif
    }
    if (const DkCmdList pre_list = dkCmdBufFinishList(pre_cmd)) {
        if (queue_usable())
            dkQueueSubmitCommands(queue, pre_list);
        dkCmdBufClear(pre_cmd);
        add_command_memory(pre_cmd, 0);
    }
    pre_order = {};

#ifdef __SWITCH2__
    // neither the fence nor the next list waits for the copies
    if (order.transfer_pending != Transfer::None)
        full_barrier(cmd, order);
#endif
    const DkCmdList list = dkCmdBufFinishList(cmd);
    if (list && queue_usable())
        dkQueueSubmitCommands(queue, list);
}

void DKState::discard_lists() {
    dkCmdBufClear(pre_cmd);
    dkCmdBufClear(cmd);
    pre_order = {};
    order = {};
    pending_cpu_read = false;
    queue_state_generation++;
}

void DKState::queue_commands() {
    if (!queue_usable()) {
        discard_lists();
        return;
    }
    finish_lists();
    begin_commands();
}

void DKState::defer(std::function<void()> &&cleanup) {
    current_submission().cleanups.push_back(std::move(cleanup));
}

DkFence DKState::submit() {
    if (!queue_usable()) {
        discard_lists();
        return {};
    }

    Submission &submission = current_submission();
    submission.fence = {};

    finish_lists();
    // flush the caches of the GPU for what the CPU reads
    if (queue_usable())
        dkQueueSignalFence(queue, &submission.fence, pending_cpu_read);
    if (queue_usable())
        dkQueueFlush(queue);
    pending_cpu_read = false;

    submission.pending = true;
    for (size_t i = 0; i < rings.size(); i++)
        submission.ring_heads[i] = draw_data_held ? held_ring_heads[i] : rings[i].get_head();
    const DkFence fence = submission.fence;

    submission_head++;
    while (submission_head - submission_tail >= MAX_SUBMISSIONS && collect_submissions(true)) {
    }

    begin_commands();
    return fence;
}

bool DKState::collect_submissions(bool wait, bool even_if_aborted) {
    rings[RING_READBACK].release_until(readback_processed_head.load(std::memory_order_acquire));

    if (!queue_usable())
        return false;

    bool collected = false;
    while (submission_tail != submission_head) {
        Submission &oldest = submissions[submission_tail % MAX_SUBMISSIONS];

        DkResult result = dkFenceWait(&oldest.fence, 0);
        while (result == DkResult_Timeout && wait && !collected) {
            if ((render_abort.load(std::memory_order_relaxed) && !even_if_aborted) || !queue_usable())
                return false;
            result = dkFenceWait(&oldest.fence, WAIT_SLICE_NS);
        }
        if (result == DkResult_Timeout)
            break;
        if (result != DkResult_Success) {
            LOG_CRITICAL("Could not wait for the GPU: the queue is in an error state");
            device_lost.store(true, std::memory_order_release);
            return false;
        }

        for (size_t i = 0; i < rings.size(); i++) {
            if (i != RING_READBACK)
                rings[i].release_until(oldest.ring_heads[i]);
        }
        for (auto &cleanup : oldest.cleanups)
            cleanup();
        oldest.cleanups.clear();
        free_command_chunks.insert(free_command_chunks.end(), oldest.command_chunks.begin(), oldest.command_chunks.end());
        oldest.command_chunks.clear();
        oldest.pending = false;

        submission_tail++;
        collected = true;
    }
    return collected;
}

void DKState::wait_idle() {
    submit();
    while (collect_submissions(true, true)) {
    }
}

void DKState::release_readback() {
    const uint64_t head = rings[RING_READBACK].get_head();
    if (request_queue.push(ReadbackDoneRequest{ head }))
        readback_requested_head = head;
}

void DKState::drain_request_queue(const bool wait_for_gpu) {
    if (!gpu_request_wait_thread.joinable())
        return;

    // The callback may outlive this wait if rendering aborts.
    const auto promise = std::make_shared<std::promise<void>>();
    auto callback = std::make_unique<CallbackRequestFunction>([promise]() { promise->set_value(); });
    if (!request_queue.push(CallbackRequest{ callback.get(), wait_for_gpu }))
        return;
    callback.release();

    // The wait thread can stop at any time.
    const auto future = promise->get_future();
    while (future.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
        if (render_abort.load(std::memory_order_relaxed) || request_queue.is_aborted())
            break;
    }
}

void DKState::new_frame() {
    if (render_abort.load(std::memory_order_relaxed) || request_queue.is_aborted() || device_lost.load(std::memory_order_acquire)) {
        {
            const std::lock_guard<std::mutex> lock(command_finish_one_mutex);
            render_abort.store(true, std::memory_order_relaxed);
        }
        command_finish_one.notify_all();
        return;
    }

    surface_cache.clear_surfaces_changed();

    frame_submissions[frame_timestamp % MAX_FRAMES_RENDERING] = submission_head;
    frame_timestamp++;

    // wait for the frame that had this entry, so that at most MAX_FRAMES_RENDERING are in flight
    const uint64_t oldest_frame_end = frame_submissions[frame_timestamp % MAX_FRAMES_RENDERING];
    while (submission_tail < oldest_frame_end && collect_submissions(true)) {
    }
    collect_submissions(false);
}

void new_frame(DKContext &context) {
    context.state.new_frame();
}

void signal_sync_object(DKState &state, SceGxmSyncObject *sync_object, uint32_t timestamp) {
    state.request_queue.push(SyncSignalRequest{ sync_object, timestamp });
}

// page by page, as the rows can cross into another mapping
static void copy_readback_to_guest(const MemState &mem, Address address, const uint8_t *source, uint32_t size, const renderer::texture::ReadbackRows &rows) {
    const uint32_t row_count = rows.count ? rows.count : 1;
    const uint32_t row_stride = rows.count ? rows.stride : size;
    const uint32_t row_bytes = rows.count ? rows.row_bytes : size;
    for (uint32_t row = 0; row < row_count; ++row) {
        const uint32_t row_offset = row * row_stride;
        uint32_t copied = 0;
        while (copied < row_bytes) {
            const Address destination = address + row_offset + copied;
            const uint32_t bytes = std::min<uint32_t>(row_bytes - copied, KiB(4) - destination % KiB(4));
            memcpy(Ptr<uint8_t>(destination).get(mem), source + row_offset + copied, bytes);
            copied += bytes;
        }
    }
}

void DKState::wait_thread_function(const MemState &mem) {
    switch_pin_to_hardware_priority("Deko3D wait thread", 45);

    // the last fence also covers the ones before
    DkFence fence{};
    bool has_fence = false;

    const auto wait_for_fence = [&]() {
        while (has_fence) {
            if (!queue_usable() || request_queue.is_aborted())
                break;
            const DkResult result = dkFenceWait(&fence, WAIT_SLICE_NS);
            if (result == DkResult_Success)
                break;
            if (result != DkResult_Timeout) {
                // No fence will ever signal again. Keep this thread alive so queued requests still
                // complete and unblock the guest; the frontend closes the session once it sees the flag.
                LOG_CRITICAL("Deko3D wait thread: the queue is in an error state.");
                device_lost.store(true, std::memory_order_release);
                break;
            }
        }
        has_fence = false;
    };

    while (true) {
        auto wait_request = request_queue.pop();
        if (!wait_request)
            break;

        std::visit(overloaded{
                       [&](FenceWaitRequest &request) {
                           fence = request.fence;
                           has_fence = true;
                       },
                       [&](NotificationRequest &request) {
                           if (request.notifications[0].address || request.notifications[1].address) {
                               wait_for_fence();

                               // same as in handle_sync_surface_data
                               std::unique_lock<std::mutex> lock(notification_mutex);
                               if (request.notifications[0].address)
                                   *request.notifications[0].address.get(mem) = request.notifications[0].value;
                               if (request.notifications[1].address)
                                   *request.notifications[1].address.get(mem) = request.notifications[1].value;

                               // unlocking before a notify should be faster
                               lock.unlock();
                               notification_ready.notify_all();
                               renderer::signal_gpu_event();
                           }
                       },
                       [&](SyncSignalRequest &request) {
                           wait_for_fence();
                           renderer::subject_done(request.sync, request.timestamp);
                       },
                       [&](BufferSyncRequest &request) {
                           wait_for_fence();
                           const auto span = request.rows.count ? request.rows.span_size() : std::optional<uint32_t>(request.size);
                           if (!span || *span != request.size || !is_valid_addr_range_size(mem, request.location, request.size)) {
                               LOG_ERROR("Invalid surface readback range");
                               return;
                           }
                           // drop the stale cache lines
                           armDCacheFlush(const_cast<uint8_t *>(request.source), request.size);
                           copy_readback_to_guest(mem, request.location, request.source, request.size, request.rows);
                       },
                       [&](VisibilityResolveRequest &request) {
                           wait_for_fence();
                           resolve_visibility(mem, request);
                       },
                       [&](ReadbackDoneRequest &request) {
                           readback_processed_head.store(request.head, std::memory_order_release);
                       },
                       [&](PostSurfaceSyncRequest &request) {
                           wait_for_fence();
                           surface_cache.perform_post_surface_sync(mem, request);
                       },
                       [&](CallbackRequest &request) {
                           if (request.wait_for_gpu)
                               wait_for_fence();
                           if (request.callback) {
                               (*request.callback)();
                               delete request.callback;
                           }
                       } },
            *wait_request);
    }
}

} // namespace renderer::deko3d
