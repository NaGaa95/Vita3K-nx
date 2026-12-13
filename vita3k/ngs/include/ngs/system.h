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

#pragma once

#include <mem/mempool.h>
#include <mem/ptr.h>
#include <ngs/common.h>
#include <ngs/hw_mixer.h>
#include <ngs/scheduler.h>
#include <ngs/types.h>
#include <util/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

struct MemState;
struct KernelState;

namespace ngs {
// random number of bytes to make sure nothing bad happens
constexpr uint32_t default_passthrough_parameter_size = 140;
constexpr uint32_t default_normal_parameter_size = 100;

struct State;
struct Voice;
enum VoiceState {
    VOICE_STATE_AVAILABLE,
    VOICE_STATE_ACTIVE,
    VOICE_STATE_FINALIZING,
    VOICE_STATE_UNLOADING,
};

struct Patch {
    int32_t output_index;
    int32_t output_sub_index;
    int32_t dest_index;
    Ptr<ngs::Voice> dest;
    Ptr<ngs::Voice> source;

    float volume_matrix[2][2];

    bool is_active() const;
};

struct ModuleLogicalState {
    virtual ~ModuleLogicalState() = default;
};

struct ModuleRuntimeState {
    virtual ~ModuleRuntimeState() = default;
};

struct PCMFrameQueue {
    std::vector<float> samples;
    uint32_t read_offset_frames = 0;

    void clear() {
        samples.clear();
        read_offset_frames = 0;
    }

    bool empty() const {
        return available_frames() == 0;
    }

    uint32_t total_frames() const {
        return static_cast<uint32_t>(samples.size() / 2);
    }

    uint32_t available_frames() const {
        const uint32_t total = total_frames();
        return (read_offset_frames >= total) ? 0 : (total - read_offset_frames);
    }

    void compact() {
        if (read_offset_frames == 0) {
            return;
        }

        if (read_offset_frames >= total_frames()) {
            clear();
            return;
        }

        samples.erase(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(read_offset_frames) * 2);
        read_offset_frames = 0;
    }

    uint8_t *append_uninitialized_bytes(const uint32_t frames) {
        const size_t old_samples = samples.size();
        samples.resize(old_samples + static_cast<size_t>(frames) * 2);
        return reinterpret_cast<uint8_t *>(samples.data() + old_samples);
    }

    void append_bytes(const uint8_t *source, const uint32_t frames) {
        if (frames == 0) {
            return;
        }

        uint8_t *dest = append_uninitialized_bytes(frames);
        std::memcpy(dest, source, static_cast<size_t>(frames) * sizeof(float) * 2);
    }

    void append_frame(const float left, const float right) {
        samples.push_back(left);
        samples.push_back(right);
    }

    uint8_t *read_bytes() {
        if (samples.empty()) {
            return nullptr;
        }

        return reinterpret_cast<uint8_t *>(samples.data() + static_cast<size_t>(read_offset_frames) * 2);
    }

    void ensure_available_frames(const uint32_t frames) {
        const size_t required_samples = static_cast<size_t>(read_offset_frames + frames) * 2;
        if (samples.size() < required_samples) {
            samples.resize(required_samples, 0.0f);
        }
    }

    void consume_frames(const uint32_t frames) {
        read_offset_frames += std::min(frames, available_frames());
    }
};

struct PCM16FrameQueue {
    std::vector<int16_t> samples;
    uint32_t channels = 2;
    uint32_t read_offset_frames = 0;

    void clear() {
        samples.clear();
        read_offset_frames = 0;
    }

    void set_channels(const uint32_t ch) {
        const uint32_t clamped = (ch == 1) ? 1u : 2u;
        if (channels != clamped) {
            clear();
            channels = clamped;
        }
    }

    bool empty() const {
        return available_frames() == 0;
    }

    uint32_t total_frames() const {
        return channels ? static_cast<uint32_t>(samples.size() / channels) : 0;
    }

    uint32_t available_frames() const {
        const uint32_t total = total_frames();
        return (read_offset_frames >= total) ? 0 : (total - read_offset_frames);
    }

    void compact() {
        if (read_offset_frames == 0)
            return;
        if (read_offset_frames >= total_frames()) {
            clear();
            return;
        }
        samples.erase(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(read_offset_frames) * channels);
        read_offset_frames = 0;
    }

    int16_t *append_uninitialized(const uint32_t frames) {
        const size_t old_samples = samples.size();
        samples.resize(old_samples + static_cast<size_t>(frames) * channels);
        return samples.data() + old_samples;
    }

    void append(const int16_t *source, const uint32_t frames) {
        if (frames == 0)
            return;
        int16_t *dest = append_uninitialized(frames);
        std::memcpy(dest, source, static_cast<size_t>(frames) * channels * sizeof(int16_t));
    }

    const int16_t *read_ptr() const {
        if (samples.empty())
            return nullptr;
        return samples.data() + static_cast<size_t>(read_offset_frames) * channels;
    }

    void consume_frames(const uint32_t frames) {
        read_offset_frames += std::min(frames, available_frames());
    }
};

// Migrate a short software-decoded float32 tail (at system sample rate) into
// the source-rate PCM16 queue so a voice never stays stuck in software mode.
inline void migrate_pcm_to_pcm16(PCMFrameQueue &src_q, PCM16FrameQueue &dst_q, const uint32_t target_ch, const double step) {
    const uint32_t leftover = src_q.available_frames();
    if (leftover == 0)
        return;
    const float *src = reinterpret_cast<const float *>(src_q.read_bytes());
    const uint32_t ch = (target_ch == 1) ? 1u : 2u;
    dst_q.set_channels(ch);
    auto to_s16 = [](const float v) -> int16_t {
        return static_cast<int16_t>(std::clamp(v * 32768.0f, -32768.0f, 32767.0f));
    };
    if (std::fabs(step - 1.0) <= 1.0e-5) {
        int16_t *dst = dst_q.append_uninitialized(leftover);
        if (ch == 1) {
            for (uint32_t i = 0; i < leftover; i++)
                dst[i] = to_s16((src[i * 2 + 0] + src[i * 2 + 1]) * 0.5f);
        } else {
            for (uint32_t i = 0; i < leftover * 2; i++)
                dst[i] = to_s16(src[i]);
        }
    } else {
        const uint32_t out_frames = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(static_cast<double>(leftover) * step)));
        int16_t *dst = dst_q.append_uninitialized(out_frames);
        const double inv_step = 1.0 / step;
        for (uint32_t i = 0; i < out_frames; i++) {
            const double pos = std::min(static_cast<double>(i) * inv_step, static_cast<double>(leftover - 1));
            const uint32_t idx0 = static_cast<uint32_t>(pos);
            const uint32_t idx1 = std::min(idx0 + 1, leftover - 1);
            const float frac = static_cast<float>(pos - static_cast<double>(idx0));
            const float l = src[idx0 * 2 + 0] + (src[idx1 * 2 + 0] - src[idx0 * 2 + 0]) * frac;
            const float r = src[idx0 * 2 + 1] + (src[idx1 * 2 + 1] - src[idx0 * 2 + 1]) * frac;
            if (ch == 1) {
                dst[i] = to_s16((l + r) * 0.5f);
            } else {
                dst[i * 2 + 0] = to_s16(l);
                dst[i * 2 + 1] = to_s16(r);
            }
        }
    }
    src_q.clear();
}

struct VoiceHwState {
    HwVoiceHandle handle = INVALID_HW_VOICE;
    int channels = 0;
    int sample_rate = 0;
    bool has_sw_input = false;

    // Per-tick offload scratch used during VoiceScheduler::update.
    bool tick_use_hw = false;
    bool tick_produced_pcm16 = false;
    uint32_t tick_pcm16_frames = 0;
    int tick_pcm16_channels = 0;
    double tick_step = 1.0;
    std::vector<int16_t> tick_pcm16;
};

// A voice ended after a second on an empty buffer (ModuleData::starved): counted
// for the scheduler's census, and the first ones logged with the buffer they waited
// on, so a log shows which games end their sounds that way.
extern std::atomic<uint32_t> starved_voice_ends;
void log_starved_end(const char *module, int32_t buffer_index, uint32_t buffer, int32_t bytes_count,
    int32_t loop_count, int32_t next_buffer_index, int32_t bytes_played);

struct ModuleData {
    Voice *parent;
    uint32_t index;
    VoiceHwState *hw = nullptr;

    Ptr<void> callback;
    Ptr<void> user_data;

    bool is_bypassed;

    std::vector<uint8_t> guest_state_data; ///< guest-visible voice state
    std::vector<uint8_t> scratch_data; ///< temp local data storage for module
    std::unique_ptr<ModuleLogicalState> logical_state; ///< non-guest state needed to resume processing later
    std::unique_ptr<ModuleRuntimeState> runtime_state; ///< host runtime objects rebuilt from logical state

    SceNgsBufferInfo info;
    std::vector<uint8_t> last_info;

    enum Flags {
        PARAMS_LOCK = 1 << 0,
    };

    uint8_t flags;

    // Updates in a row that this module's playing voice had nothing to play because
    // its buffer is empty. Vista waits on an empty buffer (a stream refilled a little
    // late carries on) where upstream Vita3K ends the voice at once; waited on for
    // ever, a sound a game ends by emptying its buffer kept its voice, until Tearaway
    // had all 36 taken and went silent (2026-12). Reset at key-on (Voice::transition).
    uint32_t starved_updates = 0;
    // One more such update (or, with |waiting| false, none): true once it has waited
    // a second, when the module ends the voice with END_OF_DATA.
    bool starved(bool waiting);

    explicit ModuleData();

    template <typename T>
    T *get_state() {
        if (guest_state_data.empty()) {
            guest_state_data.resize(sizeof(T));
            new (&guest_state_data[0]) T();
        }

        return reinterpret_cast<T *>(&guest_state_data[0]);
    }

    template <typename T>
    T *get_logical_state() {
        if (!logical_state) {
            logical_state = std::make_unique<T>();
        }

        return static_cast<T *>(logical_state.get());
    }

    template <typename T>
    T *get_runtime_state() {
        if (!runtime_state) {
            runtime_state = std::make_unique<T>();
        }

        return static_cast<T *>(runtime_state.get());
    }

    template <typename T>
    T *get_parameters(const MemState &mem) {
        if (flags & PARAMS_LOCK) {
            // Use our previous set of data
            return reinterpret_cast<T *>(&last_info[0]);
        }

        return info.data.cast<T>().get(mem);
    }

    void invoke_callback(KernelState &kern, const MemState &mem, const SceUID thread_id, const uint32_t reason1,
        const uint32_t reason2, Address reason_ptr);
    bool invoke_callback(KernelState &kern, const MemState &mem, SceUID thread_id, uint32_t reason1,
        uint32_t reason2, Address reason_ptr, std::unique_lock<std::recursive_mutex> &scheduler_lock,
        std::unique_lock<std::mutex> &voice_lock);

    SceNgsBufferInfo *lock_params(const MemState &mem);
    bool unlock_params(const MemState &mem);

    void ensure_scratch_size(const size_t size) {
        if (scratch_data.size() < size) {
            scratch_data.resize(size);
        }
    }

    VoiceHwState &hw_state() const;
};

class Module {
public:
    virtual ~Module() = default;

    virtual void set_default_preset(const MemState &mem, ModuleData &data) {}
    virtual bool process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) = 0;
    virtual uint32_t module_id() const { return 0; }
    virtual uint32_t get_buffer_parameter_size() const = 0;
    virtual uint32_t get_guest_state_size() const { return 0; }
    virtual std::unique_ptr<ModuleLogicalState> create_logical_state() const { return nullptr; }
    virtual std::unique_ptr<ModuleRuntimeState> create_runtime_state() const { return nullptr; }
    virtual void on_state_change(const MemState &mem, ModuleData &v, const VoiceState previous) {}
    virtual void on_param_change(const MemState &mem, ModuleData &data) {}
    virtual void cleanup_voice_state(ModuleData &data) {}

    virtual void initialize_voice_data(ModuleData &data) const {
        const uint32_t guest_state_size = get_guest_state_size();
        if (guest_state_size != 0) {
            data.guest_state_data.assign(guest_state_size, 0);
        } else {
            data.guest_state_data.clear();
        }

        data.scratch_data.clear();
        data.logical_state = create_logical_state();
        data.runtime_state = create_runtime_state();
    }
};

static constexpr uint32_t MAX_VOICE_OUTPUT = 4;

struct VoiceDefinition {
    BussType type;
    uint32_t output_count;
};

struct VoiceProduct {
    uint8_t reserved[2];
    uint8_t *data;
};

struct VoiceInputManager {
    using PCMInput = std::vector<uint8_t>;
    using PCMInputs = std::vector<PCMInput>;

    PCMInputs inputs;

    void init(const uint32_t granularity, const uint16_t total_input);
    void reset_inputs();

    PCMInput *get_input_buffer_queue(const int32_t index);
    int32_t receive(const MemState &mem, Patch *patch, const VoiceProduct &data);
};

struct Voice {
    Rack *rack;

    VoiceState state;
    bool is_pending;
    bool is_paused;
    bool is_keyed_off;
    uint32_t frame_count;
    // Voices are placed into game memory with 4-byte alignment, so this must not
    // be a 64-bit atomic: misaligned exclusives fault on ARM.
    std::atomic<uint32_t> state_generation = 0;

    using Patches = std::vector<Ptr<Patch>>;
    using PatchTable = std::array<Patches, MAX_OUTPUT_PORT>;

    VoiceInputManager inputs;

    VoiceProduct products[MAX_VOICE_OUTPUT];

    // Gain for the implicit master route when the guest's patch handle is missing.
    float implicit_volume_matrix[2][2] = { { 1.0f, 0.0f }, { 0.0f, 1.0f } };

    Ptr<void> finished_callback;
    Ptr<void> finished_callback_user_data;

    // Kept outside game memory, which games can write over.
    struct HostRef {
        std::vector<ModuleData> *datas = nullptr;
        PatchTable *patches = nullptr;
        std::mutex *mutex = nullptr;
        VoiceHwState *hw = nullptr;
    };
    HostRef host_ref();
    std::vector<ModuleData> &datas();
    PatchTable &patches();
    std::mutex &mutex();
    VoiceHwState &hw_state();
    void release_host_state();

    void init(Rack *mama);

    ModuleData *module_storage(const uint32_t index);

    bool remove_patch(const MemState &mem, const Ptr<Patch> patch);
    Ptr<Patch> patch(const MemState &mem, const int32_t index, int32_t subindex, int32_t dest_index, Ptr<Voice> source, Ptr<Voice> dest);

    void transition(const MemState &mem, const VoiceState new_state);
    bool parse_params(const MemState &mem, const SceNgsModuleParamHeader *header);
    // Return the number of errors that happened
    SceInt32 parse_params_block(const MemState &mem, const SceNgsModuleParamHeader *header, const SceUInt32 size);
    bool set_preset(const MemState &mem, const SceNgsVoicePreset *preset);

    void invoke_callback(KernelState &kernel, const MemState &mem, const SceUID thread_id, Ptr<void> callback, Ptr<void> user_data,
        const uint32_t module_id, const uint32_t reason = 0, const uint32_t reason2 = 0, Address reason_ptr = 0);
};

struct System;

struct Rack : public MempoolObject {
    System *system;
    VoiceDefinition *vdef;

    int32_t channels_per_voice;
    int32_t max_patches_per_input;
    int32_t patches_per_output;

    std::vector<Ptr<Voice>> voices;
    std::vector<std::unique_ptr<Module>> modules;
    Ptr<void> user_data;

    explicit Rack(System *mama, const Ptr<void> memspace, const uint32_t memspace_size);

    SceNgsCallbackInfo release_callback_info(const MemState &mem) const;
    static uint32_t get_required_memspace_size(const MemState &mem, const SceNgsRackDescription *description);
};

struct System : public MempoolObject {
    int32_t max_voices;
    int32_t granularity;
    int32_t sample_rate;

    explicit System(const Ptr<void> memspace, const uint32_t memspace_size);
    static uint32_t get_required_memspace_size(SceNgsSystemInitParams *parameters);

    // Kept outside game memory, which games can write over.
    std::vector<Rack *> &racks();
    VoiceScheduler &voice_scheduler();
    HardwareMixer *hw_mixer() const;
    void set_hw_mixer(HardwareMixer *mixer);
    bool query_hw_passthrough(float &out_mix_volume, uint32_t &out_lead_in_us);
    void release_host_state();
};

inline VoiceHwState &ModuleData::hw_state() const {
    return hw ? *hw : parent->hw_state();
}

struct Rack;
struct System;

bool find_patch_owner(Address patch_addr, System *&out_system, Rack *&out_rack, Voice *&out_voice);

bool deliver_data(const MemState &mem, const std::vector<Voice *> &voice_queue, Voice *source, const uint8_t output_port,
    const VoiceProduct &data_to_deliver);
bool deliver_data_to_master(const MemState &mem, Voice *master, Voice *source, const VoiceProduct &data_to_deliver);

// Systems and racks are made in memory of their own: games give buffers too small for their racks, or overlapping ones.
Ptr<System> init_system(State &ngs, MemState &mem, const SceNgsSystemInitParams *parameters);
void release_system(State &ngs, MemState &mem, System *system);
Ptr<Rack> init_rack(MemState &mem, System *system, const SceNgsRackDescription *description);
void release_rack(State &ngs, MemState &mem, System *system, Rack *rack);
void invoke_callback(KernelState &kernel, const MemState &mem, SceUID thread_id, Ptr<void> callback, const SceNgsCallbackInfo &info);

void voice_definition_init(State &ngs, MemState &mem);
Ptr<VoiceDefinition> get_voice_definition(State &ngs, MemState &mem, ngs::BussType type);
void apply_voice_definition(VoiceDefinition *definition, std::vector<std::unique_ptr<ngs::Module>> &mods);
uint32_t get_voice_definition_size(VoiceDefinition *definition);
} // namespace ngs
