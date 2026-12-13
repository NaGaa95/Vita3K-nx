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

#include "../state.h"
#include <ngs/hw_mixer.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <switch.h>
// libnx defines BIT()/BITL() function-like macros that collide with identifiers
// elsewhere in the tree; the audio backend does not need them.
#undef BIT
#undef BITL

// Native Nintendo Switch audio backend built on the Horizon audio renderer
// (audren). Each Vita output port maps to one audren voice; the renderer
// performs sample-rate conversion and mixing in hardware, matching Vita3K's
// multi-port push model. PCM pushed by the guest is copied into a per-port
// memory-pool ring of wavebufs and queued to the voice.
class SwitchAudioAdapter : public AudioAdapter, public ngs::HardwareMixer {
public:
    explicit SwitchAudioAdapter(AudioState &audio_state);
    ~SwitchAudioAdapter() override;

    bool init() override;
    void switch_state(const bool pause) override;
    AudioOutPortPtr open_port(int nb_channels, int freq, int nb_sample) override;
    void audio_output(AudioOutPort &out_port, const void *buffer) override;
    void set_volume(AudioOutPort &out_port, float volume) override;
    int get_rest_sample(AudioOutPort &out_port) override;
    void wake_all_ports() override;
    bool handles_output_pacing() const override { return true; }
    ngs::HardwareMixer *get_ngs_hw_mixer() override { return this; }
    uint32_t get_port_queued_us(AudioOutPort &out_port) override;

    // ngs::HardwareMixer interface for offloading NGS voices to audren.
    bool available() const override;
    bool has_capacity(int channels) const override;
    void begin_batch() override;
    void end_batch() override;
    ngs::HwVoiceHandle acquire_voice(int channels, int sample_rate, const ngs::HwVoiceParams &params) override;
    bool submit_voice(ngs::HwVoiceHandle handle, const int16_t *pcm16, uint32_t frames,
        const ngs::HwVoiceParams &params, uint32_t lead_in_us) override;
    void update_voice(ngs::HwVoiceHandle handle, const ngs::HwVoiceParams &params) override;
    void set_voice_paused(ngs::HwVoiceHandle handle, bool paused) override;
    void release_voice(ngs::HwVoiceHandle handle, bool drain) override;
    void release_all_voices() override;

    // Serialises every audrv* call between the guest audio threads and the
    // renderer-update thread.
    std::mutex driver_mutex;
    AudioDriver driver{};

    int alloc_voice(int channels);
    void free_voice(int voice_id);

    // Backpressure: the update thread notifies this after each renderer frame so
    // audio_output threads that ran out of free wavebuf slots can re-check.
    std::condition_variable wait_cond;

    // Pools whose detach has been requested. The renderer applies updates on
    // its own 5 ms frame cadence, so a port close cannot wait the detach out;
    // the update thread removes each pool and frees its buffer once the state
    // reads Detached. Until then both must stay alive: Remove refuses an
    // attached pool (leaking the slot), and the service still DMA-reads its
    // memory. Guarded by driver_mutex.
    struct PendingPoolRelease {
        int mempool_id;
        void *pool;
    };
    std::vector<PendingPoolRelease> pending_pool_releases;

    // Removes and frees every pending pool the renderer has finished with.
    // driver_mutex must be held.
    void reap_detached_pools();

private:
    friend struct SwitchAudioOutPort;
    static constexpr int NGS_MAX_SLOTS = 96;
    static constexpr int NGS_WAVEBUFS_PER_VOICE = 10;

    struct NgsVoiceSlot {
        bool allocated = false;
        bool draining = false;
        bool started = false;
        bool individually_paused = false;
        int voice_id = -1;
        int channels = 1;
        int sample_rate = 48000;
        uint64_t drain_seq = 0;
        int next_wb = 0;
        std::array<AudioDriverWaveBuf, NGS_WAVEBUFS_PER_VOICE> wavebufs{};
        ngs::HwVoiceParams last_params{};
        bool have_params = false;
    };

    void update_thread_func();
    bool ensure_ngs_pool_locked();
    void apply_ngs_voice_params_locked(NgsVoiceSlot &slot, const ngs::HwVoiceParams &params);
    int alloc_voice_locked(int channels, bool for_ngs);
    void free_voice_locked(int voice_id, bool was_draining = false);
    void drop_ngs_slot_locked(NgsVoiceSlot &slot);
    bool reclaim_oldest_draining_locked();
    bool has_ready_draining_ngs_locked() const;
    void reap_draining_ngs_voices();

    bool initialized = false;
    std::atomic<bool> running{ false };
    std::thread update_thread;

    // Lock order: always acquire voice_mutex before driver_mutex when both are needed.
    std::mutex voice_mutex;
    std::vector<uint8_t> voice_used;
    std::vector<int> voice_channels;
    int used_channels = 0;
    int active_channels = 0;
    std::atomic<int> active_channels_atomic{ 0 };

    // Guarded by driver_mutex.
    std::vector<uint8_t> voice_started;
    std::vector<uint8_t> voice_individually_paused;
    bool system_paused = false;

    void *ngs_pool = nullptr;
    size_t ngs_pool_size = 0;
    int ngs_mempool_id = -1;
    std::unique_ptr<NgsVoiceSlot[]> ngs_slots;
    uint64_t next_drain_seq = 0;
    int active_slots = 0;
    std::atomic<int> active_slots_atomic{ 0 };
    std::atomic<uint32_t> draining_count{ 0 };
    std::atomic<bool> ngs_pool_failed{ false };
};

struct SwitchAudioOutPort : public AudioOutPort {
    SwitchAudioAdapter &adapter;
    int voice_id = -1;
    int channels = 2;
    int freq = 48000;
    // The voice's volume (the port's times the global one), for GameShare's software copy
    float mix_volume = 1.0f;
    std::atomic<uint32_t> queued_us{ 0 };

    // memory-pool-backed ring of PCM slots and their wavebufs
    void *pool = nullptr;
    size_t pool_size = 0;
    int mempool_id = -1;
    size_t slot_bytes = 0;
    int num_slots = 0;

    // How many guest buffers go into one wavebuf, and how long the result plays for. A voice
    // holds only four wavebufs, so a grain of a few milliseconds has to be batched or the
    // renderer can never be given enough audio to cover its own frame.
    int frames_per_wavebuf = 1;
    uint64_t wavebuf_microseconds = 0;
    // The slot being filled and how much of it is written, while a batch is incomplete.
    int fill_slot = -1;
    size_t fill_offset = 0;
    int fill_count = 0;
    std::vector<AudioDriverWaveBuf> wavebufs;
    std::mutex submit_mutex;

    // total samples ever submitted, for get_rest_sample() bookkeeping
    uint64_t submitted_samples = 0;
    uint64_t played_samples_epoch = 0;
    uint32_t last_played_samples = 0;
    bool played_samples_initialized = false;

    explicit SwitchAudioOutPort(SwitchAudioAdapter &adapter)
        : adapter(adapter) {}
    ~SwitchAudioOutPort() override;
};
