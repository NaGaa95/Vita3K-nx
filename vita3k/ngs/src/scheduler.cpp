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

#include <ngs/scheduler.h>
#include <ngs/system.h>

#include <kernel/state.h>

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <util/vector_utils.h>

namespace ngs {

bool VoiceScheduler::deque_voice(Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);

    return vector_utils::erase_first(queue, voice);
}

void VoiceScheduler::deque_insert(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    int32_t lowest_dest_pos = queue.size();

    // Check its dependencies position
    for (auto &patches : voice->patches()) {
        for (const auto patch : patches) {
            if (!patch) {
                continue;
            }

            Voice *dest = patch.get(mem)->dest.get(mem);
            if (!dest) {
                continue;
            }
            const int32_t pos = get_position(dest);

            if (pos == -1) {
                continue;
            }

            lowest_dest_pos = std::min<int32_t>(lowest_dest_pos, pos);
        }
    }

    queue.insert(queue.begin() + lowest_dest_pos, voice);
}

bool VoiceScheduler::play(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    // A voice that already plays keeps playing, back in the queue if it fell out.
    if (voice->state == VOICE_STATE_ACTIVE) {
        if (!voice->is_paused && get_position(voice) == -1)
            deque_insert(mem, voice);
        return true;
    }

    if (voice->state != VOICE_STATE_AVAILABLE)
        return false;

    // Transition
    voice->transition(mem, VOICE_STATE_ACTIVE);

    // Should Enqueue
    if (!voice->is_paused)
        deque_insert(mem, voice);

    return true;
}

bool VoiceScheduler::pause(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (!voice->is_paused) {
        voice->is_paused = true;

        // Remove from the list, a keyed off voice stays so that the next update ends it
        if (voice->state == VOICE_STATE_ACTIVE)
            deque_voice(voice);
        return true;
    }

    return false;
}

bool VoiceScheduler::resume(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (!voice->is_paused) {
        return false;
    }

    voice->is_paused = false;

    if (voice->state == VOICE_STATE_ACTIVE)
        deque_insert(mem, voice);

    return true;
}

bool VoiceScheduler::stop(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING)
        return false;

    voice->is_keyed_off = false;
    voice->transition(mem, VOICE_STATE_AVAILABLE);
    deque_voice(voice);

    voice->is_paused = false;

    return true;
}

bool VoiceScheduler::off(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE)
        return false;

    voice->transition(mem, VOICE_STATE_FINALIZING);
    // After the transition, so that the modules keep their position while an envelope releases
    voice->is_keyed_off = true;
    if (voice->is_paused)
        deque_insert(mem, voice);

    return true;
}

void VoiceScheduler::update(KernelState &kern, const MemState &mem, const SceUID thread_id) {
    std::unique_lock<std::recursive_mutex> scheduler_lock(mutex);
    is_updating = true;

    // make a copy of the queue, this way we have no issue if it is modified in a callback
    std::vector<ngs::Voice *> queue_copy = queue;

    // Do a first routine to clear inputs from previous update session
    for (ngs::Voice *voice : queue_copy) {
        voice->inputs.reset_inputs();
    }

    // Missing guest patches can leave a sole master without any source.
    ngs::Voice *implicit_master = nullptr;
    {
        ngs::Voice *master = nullptr;
        bool several_masters = false;
        for (ngs::Voice *voice : queue_copy) {
            if (voice->rack->vdef && voice->rack->vdef->type == BussType::BUSS_MASTER) {
                if (master)
                    several_masters = true;
                master = voice;
            }
        }

        bool master_has_explicit_source = false;
        for (ngs::Voice *voice : queue_copy) {
            if (voice == master)
                continue;
            for (const auto &patches : voice->patches()) {
                for (const auto &patch_ptr : patches) {
                    if (!patch_ptr)
                        continue;
                    const Patch *patch = patch_ptr.get(mem);
                    if (patch && patch->is_active() && patch->dest.get(mem) == master)
                        master_has_explicit_source = true;
                }
            }
        }

        if (master && !several_masters && !master_has_explicit_source)
            implicit_master = master;
    }

    // Only fed submixes may fall back: games also mute voices by disconnecting them.
    std::vector<ngs::Voice *> implicit_sources;
    if (implicit_master) {
        std::unordered_map<ngs::Voice *, uint32_t> incoming_count;
        std::unordered_set<ngs::Voice *> has_outgoing;

        for (ngs::Voice *voice : queue_copy) {
            for (const auto &patches : voice->patches()) {
                for (const auto &patch_ptr : patches) {
                    if (!patch_ptr)
                        continue;
                    const Patch *patch = patch_ptr.get(mem);
                    if (!patch || !patch->is_active())
                        continue;
                    ngs::Voice *dest = patch->dest.get(mem);
                    if (!dest)
                        continue;

                    const bool carries_audio = patch->volume_matrix[0][0] != 0.0f
                        || patch->volume_matrix[0][1] != 0.0f
                        || patch->volume_matrix[1][0] != 0.0f
                        || patch->volume_matrix[1][1] != 0.0f;
                    if (carries_audio)
                        has_outgoing.insert(voice);

                    incoming_count[dest]++;
                }
            }
        }

        for (ngs::Voice *voice : queue_copy) {
            if (voice == implicit_master || has_outgoing.contains(voice))
                continue;
            if (incoming_count[voice] == 0)
                continue;
            implicit_sources.push_back(voice);
        }

        std::stable_sort(implicit_sources.begin(), implicit_sources.end(),
            [&incoming_count](ngs::Voice *a, ngs::Voice *b) { return incoming_count[a] > incoming_count[b]; });

        constexpr size_t sanity_cap = 8;
        if (implicit_sources.size() > sanity_cap)
            implicit_sources.resize(sanity_cap);

        if (vector_utils::erase_first(queue_copy, implicit_master))
            queue_copy.push_back(implicit_master);
    }

    for (ngs::Voice *voice : queue_copy) {
        // Modify the state, in peace....
        std::unique_lock<std::mutex> voice_lock(voice->mutex());
        if (voice->is_paused || (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING))
            continue;

        const uint32_t generation = voice->state_generation;
        memset(voice->products, 0, sizeof(voice->products));

        bool finished = false;
        uint32_t finished_module = 0;

        std::vector<ModuleData> &datas = voice->datas();
        for (size_t i = 0; i < voice->rack->modules.size(); i++) {
            if (voice->rack->modules[i]) {
                const bool module_finished = voice->rack->modules[i]->process(kern, mem, thread_id, datas[i], scheduler_lock, voice_lock);
                if (voice->state_generation != generation || voice->is_paused) {
                    finished = false;
                    memset(voice->products, 0, sizeof(voice->products));
                    break;
                }
                if (module_finished) {
                    finished = true;
                    finished_module = voice->rack->modules[i]->module_id();
                }
            }
        }
        if (finished) {
            voice->is_keyed_off = true;
            voice->transition(mem, VOICE_STATE_FINALIZING);
            // Stop first because the callback may restart the voice.
            voice->is_keyed_off = false;
            stop(mem, voice);
            const uint32_t stopped_generation = voice->state_generation;
            if (voice->finished_callback) {
                voice_lock.unlock();
                scheduler_lock.unlock();
                voice->invoke_callback(kern, mem, thread_id, voice->finished_callback, voice->finished_callback_user_data, finished_module);
                scheduler_lock.lock();
                voice_lock.lock();
            }
            if (voice->state_generation != stopped_generation || voice->is_paused)
                memset(voice->products, 0, sizeof(voice->products));
        }

        const bool can_route_to_master = implicit_master && std::ranges::contains(implicit_sources, voice);

        for (size_t i = 0; i < voice->rack->vdef->output_count; i++) {
            if (voice->products[i].data) {
                const bool delivered = deliver_data(mem, queue_copy, voice, static_cast<uint8_t>(i), voice->products[i]);

                if (!delivered && can_route_to_master && i == 0)
                    deliver_data_to_master(mem, implicit_master, voice, voice->products[i]);
            }
        }

        voice->frame_count++;
    }

    const size_t pending_count = operations_pending.size();
    for (size_t i = 0; i < pending_count && !operations_pending.empty(); ++i) {
        const OperationPending op = operations_pending.front();
        operations_pending.pop();

        switch (op.type) {
        case PendingType::ReleaseRack: {
            const SceNgsCallbackInfo info = op.release_data.rack->release_callback_info(mem);
            release_rack(*op.release_data.state, mem, op.system, op.release_data.rack);
            scheduler_lock.unlock();
            invoke_callback(kern, mem, thread_id, Ptr<void>(op.release_data.callback), info);
            scheduler_lock.lock();
            break;
        }
        case PendingType::VoiceFinished: {
            Voice *voice = op.finished_data.voice;
            if (voice->state != VOICE_STATE_AVAILABLE || voice->state_generation != op.finished_data.generation || !voice->finished_callback)
                break;
            const auto callback = voice->finished_callback;
            const SceNgsCallbackInfo info{ Ptr<void>(voice, mem), Ptr<void>(voice->rack, mem), 0, 0, 0, {}, voice->finished_callback_user_data };
            scheduler_lock.unlock();
            invoke_callback(kern, mem, thread_id, callback, info);
            scheduler_lock.lock();
            break;
        }
        }
    }

    is_updating = false;
    condvar.notify_all();
}

int32_t VoiceScheduler::get_position(Voice *v) {
    // we assume the scheduler lock is being held when calling this function
    return vector_utils::find_index(queue, v);
}

bool VoiceScheduler::resort_to_respect_dependencies(const MemState &mem, Voice *source) {
    // this function is called by patch, which already acquired the scheduler mutex

    // Get my position
    int32_t position = get_position(source);

    if (position == -1) {
        return false;
    }

    // Check all dependencies, could be optimized- @sunho suggested dfs topological sort
    Voice::PatchTable &patches = source->patches();
    for (size_t i = 0; i < patches.size(); i++) {
        for (const auto &patch : patches[i]) {
            if (!patch || !patch.get(mem)->is_active()) {
                continue;
            }

            Voice *dest = patch.get(mem)->dest.get(mem);
            if (!dest) {
                continue;
            }
            const int32_t dest_pos = get_position(dest);

            if (dest_pos == -1) {
                // Maybe not scheduled yet. Continue
                continue;
            }

            if (dest_pos < position) {
                // Switch to the end. Resort dependencies for this one that just got sorted too.
                std::rotate(queue.begin() + dest_pos, queue.begin() + dest_pos + 1, queue.end());
                resort_to_respect_dependencies(mem, dest);
                position = get_position(source);
            }
        }
    }

    return true;
}

Ptr<Patch> VoiceScheduler::patch(const MemState &mem, SceNgsPatchSetupInfo *info) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    // First, check if these two voices are scheduled yet
    Voice *source = info->source.get(mem);
    Voice *dest = info->dest.get(mem);

    Ptr<Patch> patch = source->patch(mem, info->source_output_index, info->source_output_subindex, info->dest_input_index, info->source, info->dest);

    if (!patch) {
        return patch;
    }

    const int32_t source_pos = get_position(source);
    const int32_t dest_pos = get_position(dest);

    if (source_pos == -1 || dest_pos == -1) {
        // Later
        return patch;
    }

    resort_to_respect_dependencies(mem, source);
    return patch;
}
} // namespace ngs
