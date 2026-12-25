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

#include <cpu/state.h>
#include <kernel/state.h>

#include <ngs/modules/atrac9.h>
#include <ngs/modules/mixer.h>
#include <ngs/state.h>
#include <ngs/system.h>
#include <util/lock_and_find.h>

#include <util/vector_utils.h>
#include <util/log.h>

#include <unordered_map>

namespace ngs {
namespace {
struct VoiceHostState {
    std::vector<ModuleData> datas;
    Voice::PatchTable patches;
    std::mutex mutex;
    VoiceHwState hw;
};

struct MasterReadSnapshot {
    uint64_t seq = 0;
    const void *guest_ptr = nullptr;
    bool non_zero = false;
    uint32_t bytes = 0;
    std::vector<uint8_t> data;
};

struct MasterPassthroughState {
    static constexpr size_t RING_SIZE = 4;
    static constexpr uint32_t REQUIRED_PROBE_MATCHES = 8;
    static constexpr uint32_t MAX_MISSED_OUTPUTS = 16;

    std::mutex mutex;
    std::array<MasterReadSnapshot, RING_SIZE> reads{};
    size_t write_idx = 0;
    uint64_t next_seq = 1;

    bool active = false;
    bool disabled = false;
    const void *probe_port = nullptr;
    uint32_t probe_matches = 0;

    const void *bound_port = nullptr;
    float bound_mix_volume = 1.0f;
    uint32_t bound_queued_us = 0;
    uint32_t updates_without_output = 0;
};

bool buffer_is_non_zero(const void *buf, const uint32_t bytes) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    uint64_t acc = 0;
    uint32_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, sizeof(w));
        acc |= w;
    }
    for (; i < bytes; i++)
        acc |= p[i];
    return acc != 0;
}

struct SystemHostState {
    std::vector<Rack *> racks;
    VoiceScheduler voice_scheduler;
    HardwareMixer *hw_mixer = nullptr;
    std::shared_ptr<MasterPassthroughState> passthrough = std::make_shared<MasterPassthroughState>();
};

struct PatchOwner {
    System *system = nullptr;
    Rack *rack = nullptr;
    Voice *voice = nullptr;
};

std::mutex host_states_mutex;
std::unordered_map<const Voice *, std::unique_ptr<VoiceHostState>> voice_host_states;
std::unordered_map<const System *, std::unique_ptr<SystemHostState>> system_host_states;
std::unordered_map<Address, PatchOwner> patch_owners;

template <typename Owner, typename HostState>
HostState &find_host_state(std::unordered_map<const Owner *, std::unique_ptr<HostState>> &states, const Owner *owner) {
    const std::lock_guard<std::mutex> guard(host_states_mutex);
    std::unique_ptr<HostState> &state = states[owner];
    if (!state)
        state = std::make_unique<HostState>();
    return *state;
}

template <typename Owner, typename HostState>
void erase_host_state(std::unordered_map<const Owner *, std::unique_ptr<HostState>> &states, const Owner *owner) {
    std::unique_ptr<HostState> state;
    const std::lock_guard<std::mutex> guard(host_states_mutex);
    const auto it = states.find(owner);
    if (it != states.end()) {
        state = std::move(it->second);
        states.erase(it);
    }
}
} // namespace

Voice::HostRef Voice::host_ref() {
    VoiceHostState &state = find_host_state(voice_host_states, this);
    return HostRef{ &state.datas, &state.patches, &state.mutex, &state.hw };
}

std::vector<ModuleData> &Voice::datas() {
    return find_host_state(voice_host_states, this).datas;
}

Voice::PatchTable &Voice::patches() {
    return find_host_state(voice_host_states, this).patches;
}

std::mutex &Voice::mutex() {
    return find_host_state(voice_host_states, this).mutex;
}

VoiceHwState &Voice::hw_state() {
    return find_host_state(voice_host_states, this).hw;
}

bool find_patch_owner(const Address patch_addr, System *&out_system, Rack *&out_rack, Voice *&out_voice) {
    const std::lock_guard<std::mutex> guard(host_states_mutex);
    const auto it = patch_owners.find(patch_addr);
    if (it == patch_owners.end())
        return false;
    out_system = it->second.system;
    out_rack = it->second.rack;
    out_voice = it->second.voice;
    return true;
}

void Voice::release_host_state() {
    HwVoiceHandle handle = INVALID_HW_VOICE;
    HardwareMixer *mixer = (rack && rack->system) ? rack->system->hw_mixer() : nullptr;
    {
        const std::lock_guard<std::mutex> guard(host_states_mutex);
        const auto it = voice_host_states.find(this);
        if (it != voice_host_states.end() && it->second) {
            handle = it->second->hw.handle;
            it->second->hw.handle = INVALID_HW_VOICE;
            for (const Patches &port : it->second->patches) {
                for (const Ptr<Patch> &owned_patch : port) {
                    if (owned_patch)
                        patch_owners.erase(owned_patch.address());
                }
            }
        }
    }
    if (mixer && handle != INVALID_HW_VOICE)
        mixer->release_voice(handle, false);
    erase_host_state(voice_host_states, this);
}

std::vector<Rack *> &System::racks() {
    return find_host_state(system_host_states, this).racks;
}

VoiceScheduler &System::voice_scheduler() {
    return find_host_state(system_host_states, this).voice_scheduler;
}

HardwareMixer *System::hw_mixer() const {
    const std::lock_guard<std::mutex> guard(host_states_mutex);
    const auto it = system_host_states.find(this);
    return (it != system_host_states.end() && it->second) ? it->second->hw_mixer : nullptr;
}

void System::set_hw_mixer(HardwareMixer *mixer) {
    find_host_state(system_host_states, this).hw_mixer = mixer;
}

bool System::query_hw_passthrough(float &out_mix_volume, uint32_t &out_lead_in_us) {
    std::shared_ptr<MasterPassthroughState> pt;
    {
        const std::lock_guard<std::mutex> guard(host_states_mutex);
        const auto it = system_host_states.find(this);
        if (it == system_host_states.end() || !it->second)
            return false;
        pt = it->second->passthrough;
    }
    const std::lock_guard<std::mutex> guard(pt->mutex);
    if (!pt->active)
        return false;
    if (++pt->updates_without_output > MasterPassthroughState::MAX_MISSED_OUTPUTS) {
        pt->active = false;
        pt->bound_port = nullptr;
        pt->probe_port = nullptr;
        pt->probe_matches = 0;
        return false;
    }
    out_mix_volume = pt->bound_mix_volume;
    const uint32_t q = pt->bound_queued_us;
    out_lead_in_us = (q > 15000) ? std::clamp<uint32_t>(q - 15000, 20000u, 40000u) : 25000u;
    return true;
}

void System::release_host_state() {
    erase_host_state(system_host_states, this);
}

void note_master_state_read(System *system, const void *guest_buf, const uint32_t bytes) {
    if (!system || !guest_buf || bytes == 0 || system->granularity <= 0)
        return;
    if (bytes != static_cast<uint32_t>(system->granularity) * 4)
        return;

    std::shared_ptr<MasterPassthroughState> pt;
    {
        const std::lock_guard<std::mutex> guard(host_states_mutex);
        const auto it = system_host_states.find(system);
        if (it == system_host_states.end() || !it->second || !it->second->hw_mixer)
            return;
        pt = it->second->passthrough;
    }

    const std::lock_guard<std::mutex> guard(pt->mutex);
    if (pt->disabled)
        return;

    MasterReadSnapshot &slot = pt->reads[pt->write_idx % MasterPassthroughState::RING_SIZE];
    pt->write_idx++;
    slot.seq = pt->next_seq++;
    slot.guest_ptr = guest_buf;
    slot.non_zero = buffer_is_non_zero(guest_buf, bytes);
    slot.bytes = bytes;
    slot.data.resize(bytes);
    std::memcpy(slot.data.data(), guest_buf, bytes);
}

void note_audio_out_output(State &ngs, const OutputPortRef &port, const void *buf, const uint32_t bytes) {
    if (!ngs.hw_mixer || !ngs.hw_mixer->available() || !buf || bytes == 0)
        return;

    const std::lock_guard<std::mutex> systems_lock(ngs.systems_mutex);
    for (System *system : ngs.systems) {
        if (!system || port.channels != 2 || port.freq != system->sample_rate
            || port.len != system->granularity || bytes != static_cast<uint32_t>(system->granularity) * 4)
            continue;

        std::shared_ptr<MasterPassthroughState> pt;
        {
            const std::lock_guard<std::mutex> guard(host_states_mutex);
            const auto it = system_host_states.find(system);
            if (it == system_host_states.end() || !it->second)
                continue;
            pt = it->second->passthrough;
        }

        const std::lock_guard<std::mutex> guard(pt->mutex);
        if (pt->disabled)
            continue;

        MasterReadSnapshot *matched = nullptr;
        bool has_unconsumed = false;
        bool same_ptr_modified = false;
        for (MasterReadSnapshot &snap : pt->reads) {
            if (snap.bytes != bytes)
                continue;
            has_unconsumed = true;
            if (std::memcmp(snap.data.data(), buf, bytes) == 0) {
                if (!matched || snap.seq < matched->seq)
                    matched = &snap;
            } else if (snap.guest_ptr == buf) {
                same_ptr_modified = true;
            }
        }

        if (pt->active) {
            if (port.token != pt->bound_port)
                continue;
            pt->bound_mix_volume = port.mix_volume;
            pt->bound_queued_us = port.queued_us;
            pt->updates_without_output = 0;
            if (matched) {
                matched->bytes = 0;
            } else if (has_unconsumed || buffer_is_non_zero(buf, bytes)) {
                pt->active = false;
                pt->disabled = true;
                pt->bound_port = nullptr;
                pt->probe_port = nullptr;
                pt->probe_matches = 0;
                LOG_INFO("NGS hardware mixer disabled: master buss output was modified; using software mixer");
            }
        } else {
            if (matched) {
                const bool nz = matched->non_zero;
                matched->bytes = 0;
                if (nz) {
                    if (pt->probe_port != port.token) {
                        pt->probe_port = port.token;
                        pt->probe_matches = 0;
                    }
                    pt->probe_matches++;
                    if (pt->probe_matches >= MasterPassthroughState::REQUIRED_PROBE_MATCHES) {
                        pt->active = true;
                        pt->bound_port = port.token;
                        pt->bound_mix_volume = port.mix_volume;
                        pt->bound_queued_us = port.queued_us;
                        pt->updates_without_output = 0;
                        LOG_INFO("NGS hardware mixer enabled ({} Hz, {} samples)", system->sample_rate, system->granularity);
                    }
                }
            } else if (same_ptr_modified) {
                pt->disabled = true;
                pt->probe_port = nullptr;
                pt->probe_matches = 0;
                LOG_INFO("NGS hardware mixer skipped: game modifies master buss buffer");
            } else if (pt->probe_port == port.token && has_unconsumed) {
                pt->probe_matches = 0;
            }
        }
    }
}

void note_audio_out_volume(State &ngs, const void *port_token, const float mix_volume) {
    if (!ngs.hw_mixer || !port_token)
        return;
    const std::lock_guard<std::mutex> systems_lock(ngs.systems_mutex);
    for (System *system : ngs.systems) {
        if (!system)
            continue;
        std::shared_ptr<MasterPassthroughState> pt;
        {
            const std::lock_guard<std::mutex> guard(host_states_mutex);
            const auto it = system_host_states.find(system);
            if (it == system_host_states.end() || !it->second)
                continue;
            pt = it->second->passthrough;
        }
        const std::lock_guard<std::mutex> guard(pt->mutex);
        if (pt->active && pt->bound_port == port_token)
            pt->bound_mix_volume = mix_volume;
    }
}

void note_audio_out_release(State &ngs, const void *port_token) {
    if (!ngs.hw_mixer || !port_token)
        return;
    const std::lock_guard<std::mutex> systems_lock(ngs.systems_mutex);
    for (System *system : ngs.systems) {
        if (!system)
            continue;
        std::shared_ptr<MasterPassthroughState> pt;
        {
            const std::lock_guard<std::mutex> guard(host_states_mutex);
            const auto it = system_host_states.find(system);
            if (it == system_host_states.end() || !it->second)
                continue;
            pt = it->second->passthrough;
        }
        const std::lock_guard<std::mutex> guard(pt->mutex);
        if (pt->bound_port == port_token) {
            pt->active = false;
            pt->bound_port = nullptr;
            pt->probe_matches = 0;
        }
        if (pt->probe_port == port_token) {
            pt->probe_port = nullptr;
            pt->probe_matches = 0;
        }
    }
}

Rack::Rack(System *mama, const Ptr<void> memspace, const uint32_t memspace_size)
    : MempoolObject(memspace, memspace_size)
    , system(mama) {}

System::System(const Ptr<void> memspace, const uint32_t memspace_size)
    : MempoolObject(memspace, memspace_size)
    , max_voices(0)
    , granularity(0)
    , sample_rate(0) {}

bool Patch::is_active() const {
    return output_sub_index != -1;
}

void VoiceInputManager::init(const uint32_t granularity, const uint16_t total_input) {
    inputs.resize(total_input);

    for (auto &input : inputs) {
        // FLTP and maximum channel count
        input.resize(granularity * 8);
    }

    reset_inputs();
}

void VoiceInputManager::reset_inputs() {
    for (auto &input : inputs) {
        std::ranges::fill(input, 0);
    }
}

VoiceInputManager::PCMInput *VoiceInputManager::get_input_buffer_queue(const int32_t index) {
    if (index >= inputs.size()) {
        return nullptr;
    }

    return &inputs[index];
}

int32_t VoiceInputManager::receive(const MemState &mem, ngs::Patch *patch, const VoiceProduct &product) {
    Voice *source = patch->source.get(mem);
    Voice *dest = patch->dest.get(mem);
    if (!source || !dest) {
        return -1;
    }

    PCMInput *input = get_input_buffer_queue(patch->dest_index);

    if (!input) {
        return -1;
    }

    float *dest_buffer = reinterpret_cast<float *>(input->data());
    const float *data_to_mix_in = reinterpret_cast<const float *>(product.data);

    float volume_matrix[2][2];
    memcpy(volume_matrix, patch->volume_matrix, sizeof(volume_matrix));

    // we always use stereo internally, so make sure not to add too many channels
    if (source->rack->channels_per_voice == 1) {
        volume_matrix[1][0] = 0.0f;
        volume_matrix[1][1] = 0.0f;
    }

    if (dest->rack->channels_per_voice == 1) {
        volume_matrix[0][1] = 0.0f;
        volume_matrix[1][1] = 0.0f;
    }

    // Try mixing, also with the use of this volume matrix
    // Dest is our voice to receive this data.
    for (int32_t k = 0; k < dest->rack->system->granularity; k++) {
        dest_buffer[k * 2] = std::clamp(dest_buffer[k * 2] + data_to_mix_in[k * 2] * volume_matrix[0][0]
                + data_to_mix_in[k * 2 + 1] * volume_matrix[1][0],
            -1.0f, 1.0f);
        dest_buffer[k * 2 + 1] = std::clamp(dest_buffer[k * 2 + 1] + data_to_mix_in[k * 2] * volume_matrix[0][1] + data_to_mix_in[k * 2 + 1] * volume_matrix[1][1], -1.0f, 1.0f);
    }

    dest->hw_state().has_sw_input = true;
    return 0;
}

ModuleData::ModuleData()
    : callback(0)
    , user_data(0)
    , is_bypassed(false)
    , flags(0) {
}

std::atomic<uint32_t> starved_voice_ends{ 0 };

void log_starved_end(const char *module, const int32_t buffer_index, const uint32_t buffer, const int32_t bytes_count,
    const int32_t loop_count, const int32_t next_buffer_index, const int32_t bytes_played) {
    const uint32_t ended = starved_voice_ends.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ended <= 40)
        LOG_INFO("NGS: ended a {} voice after a second on an empty buffer (buffer {} at 0x{:X}: {} bytes, loop {}, next {}; {} bytes played since key-on)",
            module, buffer_index, buffer, bytes_count, loop_count, next_buffer_index, bytes_played);
    else if (ended == 41)
        LOG_INFO("NGS: more voices ended after a second on an empty buffer; the census counts them");
}

bool ModuleData::starved(const bool waiting) {
    if (!waiting) {
        starved_updates = 0;
        return false;
    }
    const System *system = parent->rack->system;
    const uint32_t second = system->granularity > 0 && system->sample_rate > 0
        ? std::max<uint32_t>(1, static_cast<uint32_t>(system->sample_rate / system->granularity))
        : 94;
    return ++starved_updates >= second;
}

SceNgsBufferInfo *ModuleData::lock_params(const MemState &mem) {
    const std::lock_guard<std::mutex> guard(parent->mutex());

    // Save a copy of previous set of data
    if (flags & PARAMS_LOCK) {
        return nullptr;
    }

    const uint8_t *current_data = info.data.cast<const uint8_t>().get(mem);
    last_info.resize(info.size);
    memcpy(last_info.data(), current_data, info.size);

    flags |= PARAMS_LOCK;

    return &info;
}

bool ModuleData::unlock_params(const MemState &mem) {
    const std::lock_guard<std::mutex> guard(parent->mutex());

    // Without a lock there are no previous parameters to compare with.
    if (!(flags & PARAMS_LOCK))
        return false;

    parent->rack->modules[index]->on_param_change(mem, *this);
    flags &= ~PARAMS_LOCK;

    return true;
}

void ModuleData::invoke_callback(KernelState &kernel, const MemState &mem, const SceUID thread_id, const uint32_t reason1,
    const uint32_t reason2, Address reason_ptr) {
    return parent->invoke_callback(kernel, mem, thread_id, callback, user_data, parent->rack->modules[index]->module_id(),
        reason1, reason2, reason_ptr);
}

bool ModuleData::invoke_callback(KernelState &kernel, const MemState &mem, const SceUID thread_id, const uint32_t reason1,
    const uint32_t reason2, Address reason_ptr, std::unique_lock<std::recursive_mutex> &scheduler_lock,
    std::unique_lock<std::mutex> &voice_lock) {
    const uint32_t generation = parent->state_generation;
    voice_lock.unlock();
    scheduler_lock.unlock();
    invoke_callback(kernel, mem, thread_id, reason1, reason2, reason_ptr);
    scheduler_lock.lock();
    voice_lock.lock();

    return parent->state_generation == generation && !parent->is_paused
        && (parent->state == VOICE_STATE_ACTIVE || parent->state == VOICE_STATE_FINALIZING);
}

void Voice::init(Rack *mama) {
    rack = mama;
    state = VoiceState::VOICE_STATE_AVAILABLE;
    is_pending = false;
    is_paused = false;
    is_keyed_off = false;

    // Drop what a voice left at this address without being released.
    release_host_state();
    const HostRef host = host_ref();
    host.datas->resize(mama->modules.size());
    for (ModuleData &md : *host.datas)
        md.hw = host.hw;

    for (Patches &port : *host.patches)
        port.resize(mama->patches_per_output);

    const auto input_count = std::count_if(mama->modules.begin(), mama->modules.end(), [](const auto &module) {
        return module && module->module_id() == InputMixerModule::input_mixer_module_id;
    });
    inputs.init(rack->system->granularity, std::max<uint16_t>(1, static_cast<uint16_t>(input_count)));
}

Ptr<Patch> Voice::patch(const MemState &mem, const int32_t index, int32_t subindex, int32_t dest_index, Ptr<Voice> source, Ptr<Voice> dest) {
    const std::lock_guard<std::mutex> guard(mutex());
    PatchTable &patches = this->patches();

    Voice *destination = dest.get(mem);
    if (!destination || !destination->inputs.get_input_buffer_queue(dest_index))
        return {};

    if (index >= MAX_OUTPUT_PORT) {
        // We don't have enough port for you!
        return {};
    }

    // Look if another patch has already been there
    if (subindex == -1) {
        for (int32_t i = 0; i < patches[index].size(); i++) {
            if (!patches[index][i] || (patches[index])[i].get(mem)->output_sub_index == -1) {
                subindex = i;
                break;
            }
        }
    }

    if (subindex >= patches[index].size()) {
        return {};
    }

    if (patches[index][subindex] && patches[index][subindex].get(mem)->output_sub_index != -1) {
        // You just hit an occupied subindex! You won't get to eat, stay in detention.
        return {};
    }

    if (!patches[index][subindex]) {
        // Create the patch incase it's not yet existed
        patches[index][subindex] = rack->alloc_and_init<Patch>(mem);
    }

    Patch *patch = patches[index][subindex].get(mem);

    patch->output_sub_index = subindex;
    patch->output_index = index;
    patch->dest_index = dest_index;
    patch->dest = dest;
    patch->source = source;

    // Initialize the matrix
    memset(patch->volume_matrix, 0, sizeof(patch->volume_matrix));

    {
        const std::lock_guard<std::mutex> owner_guard(host_states_mutex);
        patch_owners[patches[index][subindex].address()] = { rack ? rack->system : nullptr, rack, this };
    }

    return patches[index][subindex];
}

bool Voice::remove_patch(const MemState &mem, const Ptr<Patch> patch) {
    if (!patch) {
        return false;
    }
    const std::lock_guard<std::mutex> guard(mutex());
    bool found = false;
    for (auto &patches_1 : patches()) {
        if (std::ranges::contains(patches_1, patch)) {
            found = true;
            break;
        }
    }
    if (!found)
        return false;

    // Try to unroute. Free the destination index
    patch.get(mem)->output_sub_index = -1;

    return true;
}

ModuleData *Voice::module_storage(const uint32_t index) {
    std::vector<ModuleData> &datas = this->datas();
    if (index >= datas.size()) {
        return nullptr;
    }

    return &datas[index];
}

void Voice::transition(const MemState &mem, const VoiceState new_state) {
    const VoiceState old = state;
    state = new_state;
    state_generation++;

    std::vector<ModuleData> &datas = this->datas();
    if (new_state == VOICE_STATE_ACTIVE && old == VOICE_STATE_AVAILABLE)
        for (ModuleData &module_data : datas)
            module_data.starved_updates = 0;
    for (size_t i = 0; i < datas.size(); i++) {
        rack->modules[i]->on_state_change(mem, datas[i], old);
    }
}

bool Voice::parse_params(const MemState &mem, const SceNgsModuleParamHeader *header) {
    ModuleData *storage = module_storage(header->module_id);

    if (!storage)
        return false;

    if (storage->flags & ModuleData::PARAMS_LOCK)
        return false;

    const auto *descr = reinterpret_cast<const SceNgsParamsDescriptor *>(header + 1);
    if (descr->size > storage->info.size)
        return false;

    memcpy(storage->info.data.get(mem), descr, descr->size);

    return true;
}

SceInt32 Voice::parse_params_block(const MemState &mem, const SceNgsModuleParamHeader *header, const SceUInt32 size) {
    const SceUInt8 *data = reinterpret_cast<const SceUInt8 *>(header);
    const SceUInt8 *data_end = data + size;

    SceInt32 num_error = 0;

    // after first loop, check if other module exist
    while (data < data_end) {
        if (!parse_params(mem, header))
            num_error++;

        // increment by the size of the header alone + the descriptor size
        data += sizeof(SceNgsModuleParamHeader) + reinterpret_cast<const SceNgsParamsDescriptor *>(header + 1)->size;

        // set new header for next module
        header = reinterpret_cast<const SceNgsModuleParamHeader *>(data);
    }

    return num_error;
}

bool Voice::set_preset(const MemState &mem, const SceNgsVoicePreset *preset) {
    // we ignore the name for now
    const uint8_t *data_origin = reinterpret_cast<const uint8_t *>(preset);

    if (preset->preset_data_offset) {
        const auto *preset_data = reinterpret_cast<const SceNgsModuleParamHeader *>(data_origin + preset->preset_data_offset);
        auto nb_errors = parse_params_block(mem, preset_data, preset->preset_data_size);
        if (nb_errors > 0)
            return false;
    }

    if (preset->bypass_flags_offset) {
        const auto *bypass_flags = reinterpret_cast<const SceUInt32 *>(data_origin + preset->bypass_flags_offset);
        // should we disable bypass on all modules first?
        for (SceUInt32 i = 0; i < preset->bypass_flags_nb; i++) {
            ModuleData *module_data = module_storage(*bypass_flags);
            if (!module_data)
                return false;
            module_data->is_bypassed = true;

            bypass_flags++;
        }
    }

    return true;
}

void Voice::invoke_callback(KernelState &kernel, const MemState &mem, const SceUID thread_id, Ptr<void> callback, Ptr<void> user_data,
    const uint32_t module_id, const uint32_t reason1, const uint32_t reason2, Address reason_ptr) {
    const SceNgsCallbackInfo info{
        Ptr<void>(this, mem), Ptr<void>(rack, mem), module_id, reason1, reason2, Ptr<void>(reason_ptr), user_data
    };
    ngs::invoke_callback(kernel, mem, thread_id, callback, info);
}

void invoke_callback(KernelState &kernel, const MemState &mem, SceUID thread_id, Ptr<void> callback, const SceNgsCallbackInfo &info) {
    if (!callback) {
        return;
    }

    const ThreadStateRef thread = kernel.get_thread(thread_id);
    if (!thread)
        return;
    const Address callback_info_addr = thread->cpu->stack_alloc(sizeof(SceNgsCallbackInfo));
    *Ptr<SceNgsCallbackInfo>(callback_info_addr).get(mem) = info;

    thread->call_guest(callback.address(), { callback_info_addr });
    thread->cpu->stack_free(sizeof(SceNgsCallbackInfo));
}

SceNgsCallbackInfo Rack::release_callback_info(const MemState &mem) const {
    SceNgsCallbackInfo info{};
    info.rack_handle = Ptr<const Rack>(this, mem).cast<void>();
    info.userdata = user_data;
    return info;
}

uint32_t System::get_required_memspace_size(SceNgsSystemInitParams *parameters) {
    return sizeof(System);
}

// Nothing is kept in the buffer this is asked for, but games fit it in areas of a fixed size, so it stays small.
uint32_t Rack::get_required_memspace_size(const MemState &mem, const SceNgsRackDescription *description) {
    VoiceDefinition *definition = description->definition.get(mem);
    return sizeof(Rack) + description->voice_count * (sizeof(Voice) + get_voice_definition_size(definition) + description->patches_per_output * definition->output_count * sizeof(Patch));
}

// The two copies NGS has of a module's parameters (because of VoiceLock) are next to each other, and games write to the
// second. A module without parameters still needs room for the id that locking them writes.
static uint32_t get_parameter_block_size(const Module &module) {
    return align(2 * std::max(module.get_buffer_parameter_size(), default_normal_parameter_size), 16);
}

bool init(State &ngs, MemState &mem) {
    voice_definition_init(ngs, mem);

    return true;
}

void deinit(State &ngs, MemState &mem) {
    for (;;) {
        System *system = nullptr;
        {
            const std::lock_guard<std::mutex> systems_lock(ngs.systems_mutex);
            if (ngs.systems.empty())
                break;
            system = ngs.systems.back();
        }
        release_system(ngs, mem, system);
    }

    Atrac9Module::free_swr_contexts();

    ngs.definitions = Ptr<VoiceDefinition>(0);
    ngs.hw_mixer = nullptr;
}

Ptr<System> init_system(State &ngs, MemState &mem, const SceNgsSystemInitParams *parameters) {
    const Ptr<void> memspace(::alloc(mem, sizeof(System), "NGS system"));
    if (!memspace)
        return {};
    System *sys = new (memspace.get(mem)) System(memspace, sizeof(System));

    // Drop what a system left at this address without being released.
    sys->release_host_state();
    sys->set_hw_mixer(ngs.hw_mixer);
    sys->racks().resize(parameters->max_racks);

    sys->max_voices = parameters->max_voices;
    sys->granularity = parameters->granularity;
    sys->sample_rate = parameters->sample_rate;
    LOG_INFO("NGS system: {} Hz in blocks of {} samples, up to {} racks and {} voices",
        parameters->sample_rate, parameters->granularity, parameters->max_racks, parameters->max_voices);

    {
        const std::lock_guard<std::mutex> systems_lock(ngs.systems_mutex);
        ngs.systems.push_back(sys);
    }
    return memspace.cast<System>();
}

void release_system(State &ngs, MemState &mem, System *system) {
    // this function assumes no ngs mutex is being held
    {
        const std::lock_guard<std::mutex> systems_lock(ngs.systems_mutex);
        vector_utils::erase_first(ngs.systems, system);
    }
    for (Rack *rack : system->racks()) {
        if (!rack)
            continue;
        for (const auto &voice : rack->voices) {
            Voice *v = voice.get(mem);
            system->voice_scheduler().deque_voice(v);
            std::vector<ModuleData> &datas = v->datas();
            for (size_t i = 0; i < rack->modules.size() && i < datas.size(); i++) {
                if (rack->modules[i])
                    rack->modules[i]->cleanup_voice_state(datas[i]);
            }
            v->release_host_state();
            v->~Voice();
        }
        const Address rack_memspace = rack->memspace.address();
        rack->~Rack();
        deallocate(mem, rack_memspace);
    }

    system->racks().clear();

    system->release_host_state();
    const Address memspace = system->memspace.address();
    system->~System();
    deallocate(mem, memspace);
}

Ptr<Rack> init_rack(MemState &mem, System *system, const SceNgsRackDescription *description) {
    std::vector<std::unique_ptr<Module>> modules;
    apply_voice_definition(description->definition.get(mem), modules);

    // The parameters come after the objects, out of reach of a game writing past its own.
    const uint64_t voice_count = description->voice_count;
    const uint64_t objects_size = align(sizeof(Rack) + voice_count * (sizeof(Voice) + description->patches_per_output * MAX_OUTPUT_PORT * sizeof(Patch)), 16);
    uint64_t memspace_size = objects_size;
    for (const auto &module : modules)
        memspace_size += voice_count * get_parameter_block_size(*module);

    const Ptr<void> memspace(memspace_size <= MiB(64) ? ::alloc(mem, static_cast<uint32_t>(memspace_size), "NGS rack") : 0);
    if (!memspace)
        return {};
    memset(memspace.get(mem), 0, memspace_size);

    Rack *rack = new (memspace.get(mem)) Rack(system, memspace, static_cast<uint32_t>(objects_size));
    rack->alloc<Rack>();
    rack->modules = std::move(modules);

    // Initialize voice definition
    rack->channels_per_voice = description->channels_per_voice;
    rack->max_patches_per_input = description->max_patches_per_input;
    rack->patches_per_output = description->patches_per_output;
    rack->user_data = description->user_data;

    // Alloc spaces for voice
    rack->voices.resize(description->voice_count);
    rack->vdef = description->definition.get(mem);

    Address parameters = memspace.address() + static_cast<uint32_t>(objects_size);
    for (auto &voice : rack->voices) {
        voice = rack->alloc<Voice>();

        Voice *v = voice.get(mem);
        new (v) Voice();
        v->init(rack);

        // Allocate parameter buffer info for each voice
        const Voice::HostRef host = v->host_ref();
        std::vector<ModuleData> &datas = *host.datas;
        for (size_t i = 0; i < rack->modules.size(); i++) {
            datas[i].info.size = rack->modules[i]->get_buffer_parameter_size();
            datas[i].info.data = Ptr<void>(parameters);
            parameters += get_parameter_block_size(*rack->modules[i]);

            datas[i].parent = v;
            datas[i].index = static_cast<uint32_t>(i);
            datas[i].hw = host.hw;
            rack->modules[i]->initialize_voice_data(datas[i]);
        }
    }

    const std::lock_guard<std::recursive_mutex> guard(system->voice_scheduler().mutex);
    system->racks().push_back(rack);

    return memspace.cast<Rack>();
}

void release_rack(State &ngs, MemState &mem, System *system, Rack *rack) {
    // this function should only be called outside of ngs update and with the scheduler mutex acquired (except when releasing the system)
    if (!rack)
        return;

    for (Rack *source_rack : system->racks()) {
        if (!source_rack || source_rack == rack)
            continue;
        for (const auto &voice : source_rack->voices) {
            Voice *source = voice.get(mem);
            const std::lock_guard<std::mutex> guard(source->mutex());
            for (const auto &output : source->patches()) {
                for (const auto &handle : output) {
                    Patch *patch = handle.get(mem);
                    if (patch && std::ranges::contains(rack->voices, patch->dest)) {
                        patch->output_sub_index = -1;
                        patch->dest.reset();
                        patch->dest_index = -1;
                    }
                }
            }
        }
    }

    auto &pending = system->voice_scheduler().operations_pending;
    const size_t pending_count = pending.size();
    for (size_t i = 0; i < pending_count; ++i) {
        const auto op = pending.front();
        pending.pop();
        if (op.type != PendingType::VoiceFinished || op.finished_data.voice->rack != rack)
            pending.push(op);
    }

    // remove all queued voices
    for (const auto &voice : rack->voices) {
        Voice *v = voice.get(mem);
        system->voice_scheduler().deque_voice(v);
        // clean up host resources per voice before destroying
        std::vector<ModuleData> &datas = v->datas();
        for (size_t i = 0; i < rack->modules.size() && i < datas.size(); i++) {
            if (rack->modules[i])
                rack->modules[i]->cleanup_voice_state(datas[i]);
        }
        v->release_host_state();
        // no need to free the voice from the rack
        v->~Voice();
    }

    // remove from system
    vector_utils::erase_first(system->racks(), rack);

    const Address memspace = rack->memspace.address();
    rack->~Rack();
    deallocate(mem, memspace);
}

Ptr<VoiceDefinition> get_voice_definition(State &ngs, MemState &mem, ngs::BussType type) {
    return ngs.definitions + static_cast<int>(type);
}
} // namespace ngs
