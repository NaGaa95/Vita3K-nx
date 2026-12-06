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

#include <unordered_map>

namespace ngs {
namespace {
struct VoiceHostState {
    std::vector<ModuleData> datas;
    Voice::PatchTable patches;
    std::mutex mutex;
};

struct SystemHostState {
    std::vector<Rack *> racks;
    VoiceScheduler voice_scheduler;
};

std::mutex host_states_mutex;
std::unordered_map<const Voice *, std::unique_ptr<VoiceHostState>> voice_host_states;
std::unordered_map<const System *, std::unique_ptr<SystemHostState>> system_host_states;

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

std::vector<ModuleData> &Voice::datas() {
    return find_host_state(voice_host_states, this).datas;
}

Voice::PatchTable &Voice::patches() {
    return find_host_state(voice_host_states, this).patches;
}

std::mutex &Voice::mutex() {
    return find_host_state(voice_host_states, this).mutex;
}

void Voice::release_host_state() {
    erase_host_state(voice_host_states, this);
}

std::vector<Rack *> &System::racks() {
    return find_host_state(system_host_states, this).racks;
}

VoiceScheduler &System::voice_scheduler() {
    return find_host_state(system_host_states, this).voice_scheduler;
}

void System::release_host_state() {
    erase_host_state(system_host_states, this);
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

    return 0;
}

ModuleData::ModuleData()
    : callback(0)
    , user_data(0)
    , is_bypassed(false)
    , flags(0) {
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
    datas().resize(mama->modules.size());

    for (Patches &port : patches())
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
    while (!ngs.systems.empty()) {
        release_system(ngs, mem, ngs.systems.back());
    }

    Atrac9Module::free_swr_contexts();

    ngs.definitions = Ptr<VoiceDefinition>(0);
}

Ptr<System> init_system(State &ngs, MemState &mem, const SceNgsSystemInitParams *parameters) {
    const Ptr<void> memspace(::alloc(mem, sizeof(System), "NGS system"));
    if (!memspace)
        return {};
    System *sys = new (memspace.get(mem)) System(memspace, sizeof(System));

    // Drop what a system left at this address without being released.
    sys->release_host_state();
    sys->racks().resize(parameters->max_racks);

    sys->max_voices = parameters->max_voices;
    sys->granularity = parameters->granularity;
    sys->sample_rate = parameters->sample_rate;

    ngs.systems.push_back(sys);
    return memspace.cast<System>();
}

void release_system(State &ngs, MemState &mem, System *system) {
    // this function assumes no ngs mutex is being held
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
        ::free(mem, rack_memspace);
    }

    system->racks().clear();

    vector_utils::erase_first(ngs.systems, system);
    system->release_host_state();
    const Address memspace = system->memspace.address();
    system->~System();
    ::free(mem, memspace);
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
        std::vector<ModuleData> &datas = v->datas();
        for (size_t i = 0; i < rack->modules.size(); i++) {
            datas[i].info.size = rack->modules[i]->get_buffer_parameter_size();
            datas[i].info.data = Ptr<void>(parameters);
            parameters += get_parameter_block_size(*rack->modules[i]);

            datas[i].parent = v;
            datas[i].index = static_cast<uint32_t>(i);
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
    ::free(mem, memspace);
}

Ptr<VoiceDefinition> get_voice_definition(State &ngs, MemState &mem, ngs::BussType type) {
    return ngs.definitions + static_cast<int>(type);
}
} // namespace ngs
