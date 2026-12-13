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

#include "audio/impl/switch_audio.h"
#include "util/log.h"
#include "util/switch_thread.h"

#ifdef __SWITCH2__
#include <nx2_gameshare.h>

#include <array>
#include <cmath>
#include <unordered_map>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <malloc.h>

namespace {
thread_local const SwitchAudioAdapter *tls_batch_adapter = nullptr;

// Renderer voice budget shared between sceAudioOut ports and offloaded NGS voices.
// Each stereo voice consumes 2 renderer channel slots; 128 channels covers heavy NGS
// titles (60+ active voices) alongside sceAudioOut ports.
constexpr int SWITCH_NUM_VOICES = 128;
// Channels reserved exclusively for sceAudioOut ports (up to 8 stereo ports) so
// offloaded NGS voices can never starve sceAudioOutOpenPort.
constexpr int SWITCH_PORT_RESERVED_CHANNELS = 16;
// Shared NGS PCM16 mempool layout: one static zero block for startup lead-in silence
// followed by fixed 4 KiB wavebuf slots per NGS voice handle.
constexpr size_t NGS_ZERO_BLOCK_BYTES = 16384;
constexpr size_t NGS_WAVEBUF_BYTES = 4096;
// Wavebuf slots per port. Eight wavebufs give enough queue depth to avoid underruns
// without adding much latency.
constexpr int SWITCH_NUM_SLOTS = 8;
// How much audio a port keeps queued, and how long one wavebuf should play for. A renderer
// voice holds four wavebufs at a time, so with a small grain, one buffer per wavebuf leaves
// the hardware holding less audio than a renderer frame consumes and it falls behind real
// time. Grains at or above the threshold already cover a frame and are submitted unbatched.
constexpr uint64_t SWITCH_TARGET_QUEUE_US = 60000;
constexpr uint64_t SWITCH_TARGET_WAVEBUF_US = 20000;
constexpr uint64_t SWITCH_COALESCE_BELOW_US = 5000;

constexpr AudioRendererConfig AR_CONFIG = {
    .output_rate = AudioRendererOutputRate_48kHz,
    .num_voices = SWITCH_NUM_VOICES,
    .num_effects = 0,
    .num_sinks = 1,
    .num_mix_objs = 1,
    .num_mix_buffers = 2,
};

size_t align_up(size_t v, size_t a) {
    return (v + a - 1) & ~(a - 1);
}

#ifdef __SWITCH2__
// GameShare's guest with a screen of its own hears a copy of the game. The audio DSP mixes the ports'
// voices for this console only, so the copy is mixed in software: each port's PCM, resampled to 48 kHz
// and scaled by its volume, is added into a ring at the port's own position, and the renderer-update
// thread drains it at 48 kHz into the guest's queue.
class GuestMix {
public:
    void add(const void *port, const int16_t *samples, int channels, int freq, int frames, float volume) {
        if (!nx2GameShareSeparateActive() || frames <= 0 || freq <= 0 || channels < 1)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        Cursor &cursor = cursors[port];
        const uint64_t out_frames = static_cast<uint64_t>(frames) * 48000 / static_cast<uint64_t>(freq) + 2;
        // Behind the reader or too far ahead of it (a new port, a gap): start a little ahead of it
        if (cursor.write < read || cursor.write + out_frames > read + CAPACITY)
            cursor.write = read + LEAD;
        const double step = static_cast<double>(freq) / 48000.0;
        while (cursor.phase < frames) {
            const int index = static_cast<int>(cursor.phase);
            const float fraction = static_cast<float>(cursor.phase - index);
            int32_t *frame = &ring[(cursor.write % CAPACITY) * 2];
            for (int c = 0; c < 2; c++) {
                const int source = channels == 1 ? 0 : c;
                const float a = index == 0 ? cursor.last[c] : samples[(index - 1) * channels + source];
                const float b = samples[index * channels + source];
                frame[c] += static_cast<int32_t>((a + (b - a) * fraction) * volume);
            }
            cursor.write++;
            cursor.phase += step;
        }
        cursor.phase -= frames;
        for (int c = 0; c < 2; c++)
            cursor.last[c] = samples[(frames - 1) * channels + (channels == 1 ? 0 : c)];
    }

    // Every renderer frame
    void drain() {
        if (!nx2GameShareSeparateActive()) {
            last_ns = 0;
            return;
        }
        const uint64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
        if (!last_ns) {
            last_ns = now;
            return;
        }
        carry += static_cast<double>(now - last_ns) * 48000.0 / 1e9;
        last_ns = now;
        const uint32_t frames = static_cast<uint32_t>(std::min(carry, static_cast<double>(out.size() / 2)));
        carry -= frames;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (uint32_t i = 0; i < frames; i++) {
                int32_t *frame = &ring[(read % CAPACITY) * 2];
                for (int c = 0; c < 2; c++) {
                    out[i * 2 + c] = static_cast<int16_t>(std::clamp<int32_t>(frame[c], -32768, 32767));
                    frame[c] = 0;
                }
                read++;
            }
        }
        nx2GameShareWriteGuestAudio(out.data(), frames);
    }

private:
    static constexpr uint64_t CAPACITY = 16384; // frames, about 340 ms
    static constexpr uint64_t LEAD = 2400; // 50 ms ahead of the reader
    struct Cursor {
        uint64_t write = 0;
        double phase = 0.0;
        float last[2]{};
    };
    std::mutex mutex;
    std::array<int32_t, CAPACITY * 2> ring{};
    uint64_t read = 0;
    std::unordered_map<const void *, Cursor> cursors;
    uint64_t last_ns = 0;
    double carry = 0.0;
    std::array<int16_t, 4096 * 2> out{};
};

GuestMix &guest_mix() {
    static GuestMix mix;
    return mix;
}
#endif
} // namespace

SwitchAudioAdapter::SwitchAudioAdapter(AudioState &audio_state)
    : AudioAdapter(audio_state) {}

SwitchAudioAdapter::~SwitchAudioAdapter() {
    running = false;
    wake_all_ports();
    if (update_thread.joinable())
        update_thread.join();

    if (initialized) {
        release_all_voices();
        {
            std::lock_guard<std::mutex> lock(driver_mutex);
            if (ngs_mempool_id >= 0) {
                audrvMemPoolDetach(&driver, ngs_mempool_id);
                pending_pool_releases.push_back({ ngs_mempool_id, ngs_pool });
                ngs_pool = nullptr;
                ngs_pool_size = 0;
                ngs_mempool_id = -1;
            }
        }
        // Give still-detaching pools a few renderer frames to complete.
        for (int attempt = 0; attempt < 8; attempt++) {
            {
                std::lock_guard<std::mutex> lock(driver_mutex);
                if (pending_pool_releases.empty())
                    break;
                audrvUpdate(&driver);
                reap_detached_pools();
            }
            audrenWaitFrame();
        }

        std::lock_guard<std::mutex> lock(driver_mutex);
        audrenStopAudioRenderer();
        audrvClose(&driver);
        audrenExit();
        // The service session is gone; whatever never detached can no longer be
        // read by anyone, so the buffers are safe to free now.
        for (const PendingPoolRelease &pending : pending_pool_releases)
            free(pending.pool);
        pending_pool_releases.clear();
        initialized = false;
    }
}

bool SwitchAudioAdapter::init() {
    Result rc = audrenInitialize(&AR_CONFIG);
    if (R_FAILED(rc)) {
        LOG_ERROR("audrenInitialize failed: 0x{:08x}", rc);
        return false;
    }

    rc = audrvCreate(&driver, &AR_CONFIG, 2);
    if (R_FAILED(rc)) {
        LOG_ERROR("audrvCreate failed: 0x{:08x}", rc);
        audrenExit();
        return false;
    }

    static const u8 sink_channels[] = { 0, 1 };
    const int sink = audrvDeviceSinkAdd(&driver, AUDREN_DEFAULT_DEVICE_NAME, 2, sink_channels);
    if (sink < 0) {
        LOG_ERROR("audrvDeviceSinkAdd failed: {}", sink);
        audrvClose(&driver);
        audrenExit();
        return false;
    }

    audrvUpdate(&driver);

    rc = audrenStartAudioRenderer();
    if (R_FAILED(rc)) {
        LOG_ERROR("audrenStartAudioRenderer failed: 0x{:08x}", rc);
        audrvClose(&driver);
        audrenExit();
        return false;
    }

    voice_used.assign(SWITCH_NUM_VOICES, 0);
    voice_channels.assign(SWITCH_NUM_VOICES, 0);
    voice_started.assign(SWITCH_NUM_VOICES, 0);
    voice_individually_paused.assign(SWITCH_NUM_VOICES, 0);
    used_channels = 0;
    active_channels = 0;
    active_channels_atomic.store(0, std::memory_order_relaxed);
    system_paused = false;
    ngs_slots = std::make_unique<NgsVoiceSlot[]>(NGS_MAX_SLOTS);
    active_slots = 0;
    active_slots_atomic.store(0, std::memory_order_relaxed);
    draining_count.store(0, std::memory_order_relaxed);
    ngs_pool_failed.store(false, std::memory_order_relaxed);
    initialized = true;
    running = true;
    update_thread = std::thread(&SwitchAudioAdapter::update_thread_func, this);
    LOG_INFO("Switch audren audio backend initialised ({} voices)", SWITCH_NUM_VOICES);
    return true;
}

void SwitchAudioAdapter::update_thread_func() {
    // Same reasoning as the vblank tick: this thread spends its life blocked in
    // audrenWaitFrame and only does a short update per audio frame, but late
    // updates are heard as dropouts. Keep it off the cores the emulator saturates.
    switch_pin_to_helper_core("audio thread", 43);

    while (running.load()) {
        audrenWaitFrame(); // blocks ~5 ms until the next renderer frame
        if (!running.load())
            break;
        bool reap_draining = false;
        {
            std::lock_guard<std::mutex> lock(driver_mutex);
            audrvUpdate(&driver);
            reap_detached_pools();
            if (draining_count.load(std::memory_order_relaxed) > 0)
                reap_draining = has_ready_draining_ngs_locked();
        }
        if (reap_draining)
            reap_draining_ngs_voices();
        // A wavebuf may have completed; wake any port waiting for a free slot.
        wait_cond.notify_all();
#ifdef __SWITCH2__
        guest_mix().drain();
#endif
    }
}

int SwitchAudioAdapter::alloc_voice_locked(int channels, bool for_ngs) {
    const int channel_limit = for_ngs ? (SWITCH_NUM_VOICES - SWITCH_PORT_RESERVED_CHANNELS) : SWITCH_NUM_VOICES;
    if (channels < 1 || used_channels + channels > channel_limit)
        return -1;
    for (int i = 0; i < static_cast<int>(voice_used.size()); i++) {
        if (!voice_used[i]) {
            voice_used[i] = 1;
            voice_channels[i] = channels;
            used_channels += channels;
            active_channels += channels;
            active_channels_atomic.store(active_channels, std::memory_order_relaxed);
            return i;
        }
    }
    return -1;
}

void SwitchAudioAdapter::free_voice_locked(int voice_id, bool was_draining) {
    if (voice_id < 0 || voice_id >= static_cast<int>(voice_used.size()) || !voice_used[voice_id])
        return;
    const int ch = voice_channels[voice_id];
    used_channels = std::max(0, used_channels - ch);
    if (!was_draining) {
        active_channels = std::max(0, active_channels - ch);
        active_channels_atomic.store(active_channels, std::memory_order_relaxed);
    }
    voice_used[voice_id] = 0;
    voice_channels[voice_id] = 0;
}

int SwitchAudioAdapter::alloc_voice(int channels) {
    std::lock_guard<std::mutex> lock(voice_mutex);
    return alloc_voice_locked(channels, false);
}

void SwitchAudioAdapter::free_voice(int voice_id) {
    if (voice_id < 0)
        return;
    std::lock_guard<std::mutex> lock(voice_mutex);
    free_voice_locked(voice_id);
}

bool SwitchAudioAdapter::available() const {
    if (!initialized)
        return false;
#ifdef __SWITCH2__
    if (nx2GameShareSeparateActive())
        return false;
#endif
    return true;
}

bool SwitchAudioAdapter::has_capacity(int channels) const {
    if (!available() || !ngs_slots || ngs_pool_failed.load(std::memory_order_relaxed) || channels < 1 || channels > 2)
        return false;
    // Allow acquiring when active (non-draining) slots and channels leave room for this request.
    if (active_slots_atomic.load(std::memory_order_relaxed) >= NGS_MAX_SLOTS)
        return false;
    return active_channels_atomic.load(std::memory_order_relaxed) + channels
        <= SWITCH_NUM_VOICES - SWITCH_PORT_RESERVED_CHANNELS;
}

bool SwitchAudioAdapter::ensure_ngs_pool_locked() {
    if (ngs_mempool_id >= 0 && ngs_pool)
        return true;
    if (ngs_pool_failed.load(std::memory_order_relaxed))
        return false;

    const size_t total = align_up(
        NGS_ZERO_BLOCK_BYTES + static_cast<size_t>(NGS_MAX_SLOTS) * NGS_WAVEBUFS_PER_VOICE * NGS_WAVEBUF_BYTES,
        AUDREN_MEMPOOL_ALIGNMENT);
    void *mem = memalign(AUDREN_MEMPOOL_ALIGNMENT, total);
    if (!mem) {
        LOG_ERROR("Failed to allocate {} byte shared audren mempool for NGS", total);
        ngs_pool_failed.store(true, std::memory_order_relaxed);
        return false;
    }
    memset(mem, 0, total);
    armDCacheFlush(mem, NGS_ZERO_BLOCK_BYTES);

    const int pool_id = audrvMemPoolAdd(&driver, mem, total);
    if (pool_id < 0 || !audrvMemPoolAttach(&driver, pool_id)) {
        LOG_ERROR("audrvMemPoolAdd/Attach failed for shared NGS mempool");
        if (pool_id >= 0)
            audrvMemPoolRemove(&driver, pool_id);
        free(mem);
        ngs_pool_failed.store(true, std::memory_order_relaxed);
        return false;
    }
    audrvUpdate(&driver);

    ngs_pool = mem;
    ngs_pool_size = total;
    ngs_mempool_id = pool_id;
    LOG_INFO("Shared NGS audren mempool attached ({} KiB, {} voice slots)", total / 1024, NGS_MAX_SLOTS);
    return true;
}

void SwitchAudioAdapter::apply_ngs_voice_params_locked(NgsVoiceSlot &slot, const ngs::HwVoiceParams &params) {
    const int vid = slot.voice_id;
    const bool first = !slot.have_params;
    const ngs::HwVoiceParams &prev = slot.last_params;

    if (first || params.pitch != prev.pitch)
        audrvVoiceSetPitch(&driver, vid, params.pitch);
    if (first || params.volume != prev.volume)
        audrvVoiceSetVolume(&driver, vid, params.volume);

    if (slot.channels == 1) {
        if (first || params.mix[0][0] != prev.mix[0][0])
            audrvVoiceSetMixFactor(&driver, vid, params.mix[0][0], 0, 0);
        if (first || params.mix[0][1] != prev.mix[0][1])
            audrvVoiceSetMixFactor(&driver, vid, params.mix[0][1], 0, 1);
    } else {
        if (first || params.mix[0][0] != prev.mix[0][0])
            audrvVoiceSetMixFactor(&driver, vid, params.mix[0][0], 0, 0);
        if (first || params.mix[0][1] != prev.mix[0][1])
            audrvVoiceSetMixFactor(&driver, vid, params.mix[0][1], 0, 1);
        if (first || params.mix[1][0] != prev.mix[1][0])
            audrvVoiceSetMixFactor(&driver, vid, params.mix[1][0], 1, 0);
        if (first || params.mix[1][1] != prev.mix[1][1])
            audrvVoiceSetMixFactor(&driver, vid, params.mix[1][1], 1, 1);
    }

    for (int b = 0; b < 2; b++) {
        const ngs::HwBiquad &cur = params.biquads[b];
        const ngs::HwBiquad &old = prev.biquads[b];
        if (cur.enable) {
            if (first || !old.enable || cur.num[0] != old.num[0] || cur.num[1] != old.num[1] || cur.num[2] != old.num[2]
                || cur.den[0] != old.den[0] || cur.den[1] != old.den[1]) {
                // Write pre-rounded Q2.14 coefficients directly to avoid libnx's float truncation.
                AudioRendererBiquadFilter &dst = driver.in_voices[vid].biquads[b];
                dst.enable = true;
                dst.numerator[0] = cur.num[0];
                dst.numerator[1] = cur.num[1];
                dst.numerator[2] = cur.num[2];
                dst.denominator[0] = cur.den[0];
                dst.denominator[1] = cur.den[1];
            }
        } else if (first || old.enable) {
            audrvVoiceClearBiquadFilter(&driver, vid, b);
        }
    }

    slot.last_params = params;
    slot.have_params = true;
}

void SwitchAudioAdapter::drop_ngs_slot_locked(NgsVoiceSlot &slot) {
    if (!slot.allocated)
        return;
    const bool was_draining = slot.draining;
    if (slot.voice_id >= 0) {
        audrvVoiceStop(&driver, slot.voice_id);
        audrvVoiceDrop(&driver, slot.voice_id);
        voice_started[slot.voice_id] = 0;
        voice_individually_paused[slot.voice_id] = 0;
        free_voice_locked(slot.voice_id, was_draining);
    }
    slot.allocated = false;
    slot.draining = false;
    slot.started = false;
    slot.individually_paused = false;
    slot.voice_id = -1;
    slot.have_params = false;
    slot.next_wb = 0;
    for (AudioDriverWaveBuf &wb : slot.wavebufs)
        wb.state = AudioDriverWaveBufState_Free;
    if (was_draining) {
        draining_count.fetch_sub(1, std::memory_order_relaxed);
    } else {
        active_slots = std::max(0, active_slots - 1);
        active_slots_atomic.store(active_slots, std::memory_order_relaxed);
    }
}

bool SwitchAudioAdapter::reclaim_oldest_draining_locked() {
    int best = -1;
    uint64_t oldest_seq = UINT64_MAX;
    for (int i = 0; i < NGS_MAX_SLOTS; i++) {
        if (ngs_slots[i].allocated && ngs_slots[i].draining && ngs_slots[i].drain_seq < oldest_seq) {
            oldest_seq = ngs_slots[i].drain_seq;
            best = i;
        }
    }
    if (best < 0)
        return false;
    drop_ngs_slot_locked(ngs_slots[best]);
    return true;
}

bool SwitchAudioAdapter::has_ready_draining_ngs_locked() const {
    if (system_paused || !ngs_slots)
        return false;
    for (int i = 0; i < NGS_MAX_SLOTS; i++) {
        const NgsVoiceSlot &slot = ngs_slots[i];
        if (!slot.allocated || !slot.draining)
            continue;
        bool still_playing = false;
        for (const AudioDriverWaveBuf &wb : slot.wavebufs) {
            if (wb.state != AudioDriverWaveBufState_Free && wb.state != AudioDriverWaveBufState_Done) {
                still_playing = true;
                break;
            }
        }
        if (!still_playing)
            return true;
    }
    return false;
}

void SwitchAudioAdapter::reap_draining_ngs_voices() {
    std::lock_guard<std::mutex> vlock(voice_mutex);
    std::lock_guard<std::mutex> dlock(driver_mutex);
    if (system_paused || !ngs_slots)
        return;
    for (int i = 0; i < NGS_MAX_SLOTS; i++) {
        NgsVoiceSlot &slot = ngs_slots[i];
        if (!slot.allocated || !slot.draining)
            continue;
        bool still_playing = false;
        for (const AudioDriverWaveBuf &wb : slot.wavebufs) {
            if (wb.state != AudioDriverWaveBufState_Free && wb.state != AudioDriverWaveBufState_Done) {
                still_playing = true;
                break;
            }
        }
        if (!still_playing)
            drop_ngs_slot_locked(slot);
    }
}

void SwitchAudioAdapter::begin_batch() {
    driver_mutex.lock();
    tls_batch_adapter = this;
}

void SwitchAudioAdapter::end_batch() {
    tls_batch_adapter = nullptr;
    driver_mutex.unlock();
}

ngs::HwVoiceHandle SwitchAudioAdapter::acquire_voice(int channels, int sample_rate, const ngs::HwVoiceParams &params) {
    if (!available() || !ngs_slots || (channels != 1 && channels != 2) || sample_rate <= 0)
        return ngs::INVALID_HW_VOICE;

    std::lock_guard<std::mutex> vlock(voice_mutex);
    std::lock_guard<std::mutex> dlock(driver_mutex);

    if (!ensure_ngs_pool_locked())
        return ngs::INVALID_HW_VOICE;

    // Do not reclaim draining voices if even reclaiming all of them cannot fit this request.
    if (active_slots >= NGS_MAX_SLOTS
        || active_channels + channels > SWITCH_NUM_VOICES - SWITCH_PORT_RESERVED_CHANNELS)
        return ngs::INVALID_HW_VOICE;

    auto find_free_slot = [&]() -> int {
        for (int i = 0; i < NGS_MAX_SLOTS; i++) {
            if (!ngs_slots[i].allocated)
                return i;
        }
        return -1;
    };

    int slot_idx = find_free_slot();
    int voice_id = alloc_voice_locked(channels, true);
    while ((slot_idx < 0 || voice_id < 0) && reclaim_oldest_draining_locked()) {
        if (slot_idx < 0)
            slot_idx = find_free_slot();
        if (voice_id < 0)
            voice_id = alloc_voice_locked(channels, true);
    }
    if (slot_idx < 0 || voice_id < 0) {
        if (voice_id >= 0)
            free_voice_locked(voice_id);
        return ngs::INVALID_HW_VOICE;
    }

    if (!audrvVoiceInit(&driver, voice_id, channels, PcmFormat_Int16, sample_rate)) {
        free_voice_locked(voice_id);
        return ngs::INVALID_HW_VOICE;
    }

    audrvVoiceSetDestinationMix(&driver, voice_id, AUDREN_FINAL_MIX_ID);
    audrvVoiceSetPriority(&driver, voice_id, 16);
    voice_started[voice_id] = 0;
    voice_individually_paused[voice_id] = 0;

    NgsVoiceSlot &slot = ngs_slots[slot_idx];
    slot.allocated = true;
    active_slots++;
    active_slots_atomic.store(active_slots, std::memory_order_relaxed);
    slot.draining = false;
    slot.started = false;
    slot.individually_paused = false;
    slot.voice_id = voice_id;
    slot.channels = channels;
    slot.sample_rate = sample_rate;
    slot.drain_seq = 0;
    slot.next_wb = 0;
    slot.have_params = false;
    for (AudioDriverWaveBuf &wb : slot.wavebufs) {
        wb = AudioDriverWaveBuf{};
        wb.state = AudioDriverWaveBufState_Free;
    }
    apply_ngs_voice_params_locked(slot, params);
    return slot_idx;
}

bool SwitchAudioAdapter::submit_voice(ngs::HwVoiceHandle handle, const int16_t *pcm16, uint32_t frames,
    const ngs::HwVoiceParams &params, uint32_t lead_in_us) {
    if (!available() || !ngs_slots || handle < 0 || handle >= NGS_MAX_SLOTS || !pcm16 || frames == 0)
        return false;

    std::unique_lock<std::mutex> dlock(driver_mutex, std::defer_lock);
    if (tls_batch_adapter != this)
        dlock.lock();
    NgsVoiceSlot &slot = ngs_slots[handle];
    if (!slot.allocated || slot.draining || slot.voice_id < 0 || !ngs_pool)
        return false;

    apply_ngs_voice_params_locked(slot, params);

    bool has_pending_wb = false;
    int free_count = 0;
    for (const AudioDriverWaveBuf &wb : slot.wavebufs) {
        if (wb.state == AudioDriverWaveBufState_Free || wb.state == AudioDriverWaveBufState_Done)
            free_count++;
        else
            has_pending_wb = true;
    }

    const uint32_t frame_bytes = static_cast<uint32_t>(slot.channels * sizeof(int16_t));
    const uint32_t max_frames_per_wb = static_cast<uint32_t>(NGS_WAVEBUF_BYTES / frame_bytes);
    const int data_chunks = static_cast<int>((frames + max_frames_per_wb - 1) / max_frames_per_wb);
    bool add_lead_in = (!slot.started || !has_pending_wb) && lead_in_us > 0;
    if (free_count < data_chunks)
        return false;
    if (add_lead_in && free_count < data_chunks + 1)
        add_lead_in = false;

    auto claim_wb = [&]() -> int {
        for (int attempt = 0; attempt < NGS_WAVEBUFS_PER_VOICE; attempt++) {
            const int idx = (slot.next_wb + attempt) % NGS_WAVEBUFS_PER_VOICE;
            const AudioDriverWaveBufState st = slot.wavebufs[idx].state;
            if (st == AudioDriverWaveBufState_Free || st == AudioDriverWaveBufState_Done) {
                slot.next_wb = (idx + 1) % NGS_WAVEBUFS_PER_VOICE;
                return idx;
            }
        }
        return -1;
    };

    if (add_lead_in) {
        const double lead_frames_d = (static_cast<double>(lead_in_us) * 1e-6)
            * static_cast<double>(slot.sample_rate) * static_cast<double>(params.pitch);
        const uint32_t max_zero_frames = static_cast<uint32_t>(NGS_ZERO_BLOCK_BYTES / frame_bytes);
        const uint32_t lead_frames = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::lround(lead_frames_d)), 1u, max_zero_frames);
        const int wb_idx = claim_wb();
        if (wb_idx >= 0) {
            AudioDriverWaveBuf &wb = slot.wavebufs[wb_idx];
            wb = AudioDriverWaveBuf{};
            wb.data_pcm16 = static_cast<s16 *>(ngs_pool);
            wb.size = align_up(static_cast<size_t>(lead_frames) * frame_bytes, AUDREN_BUFFER_ALIGNMENT);
            wb.start_sample_offset = 0;
            wb.end_sample_offset = static_cast<s32>(lead_frames);
            wb.state = AudioDriverWaveBufState_Free;
            audrvVoiceAddWaveBuf(&driver, slot.voice_id, &wb);
        }
    }

    uint32_t offset_frames = 0;
    while (offset_frames < frames) {
        const uint32_t chunk_frames = std::min(frames - offset_frames, max_frames_per_wb);
        const size_t chunk_bytes = static_cast<size_t>(chunk_frames) * frame_bytes;
        const int wb_idx = claim_wb();
        if (wb_idx < 0)
            return false;

        u8 *dst = static_cast<u8 *>(ngs_pool) + NGS_ZERO_BLOCK_BYTES
            + (static_cast<size_t>(handle) * NGS_WAVEBUFS_PER_VOICE + static_cast<size_t>(wb_idx)) * NGS_WAVEBUF_BYTES;
        memcpy(dst, pcm16 + static_cast<size_t>(offset_frames) * slot.channels, chunk_bytes);
        armDCacheFlush(dst, chunk_bytes);

        AudioDriverWaveBuf &wb = slot.wavebufs[wb_idx];
        wb = AudioDriverWaveBuf{};
        wb.data_pcm16 = reinterpret_cast<s16 *>(dst);
        wb.size = align_up(chunk_bytes, AUDREN_BUFFER_ALIGNMENT);
        wb.start_sample_offset = 0;
        wb.end_sample_offset = static_cast<s32>(chunk_frames);
        wb.state = AudioDriverWaveBufState_Free;
        if (!audrvVoiceAddWaveBuf(&driver, slot.voice_id, &wb))
            return false;

        offset_frames += chunk_frames;
    }

    if (!slot.started) {
        slot.started = true;
        voice_started[slot.voice_id] = 1;
        audrvVoiceSetPaused(&driver, slot.voice_id, system_paused || slot.individually_paused);
    } else if (!audrvVoiceIsPlaying(&driver, slot.voice_id) && !system_paused && !slot.individually_paused) {
        audrvVoiceStart(&driver, slot.voice_id);
    }
    return true;
}

void SwitchAudioAdapter::update_voice(ngs::HwVoiceHandle handle, const ngs::HwVoiceParams &params) {
    if (!available() || !ngs_slots || handle < 0 || handle >= NGS_MAX_SLOTS)
        return;
    std::unique_lock<std::mutex> dlock(driver_mutex, std::defer_lock);
    if (tls_batch_adapter != this)
        dlock.lock();
    NgsVoiceSlot &slot = ngs_slots[handle];
    if (!slot.allocated || slot.draining || slot.voice_id < 0)
        return;
    apply_ngs_voice_params_locked(slot, params);
}

void SwitchAudioAdapter::set_voice_paused(ngs::HwVoiceHandle handle, bool paused) {
    if (!initialized || !ngs_slots || handle < 0 || handle >= NGS_MAX_SLOTS)
        return;
    std::lock_guard<std::mutex> vlock(voice_mutex);
    std::lock_guard<std::mutex> dlock(driver_mutex);
    NgsVoiceSlot &slot = ngs_slots[handle];
    if (!slot.allocated || slot.draining || slot.voice_id < 0)
        return;
    slot.individually_paused = paused;
    voice_individually_paused[slot.voice_id] = paused ? 1 : 0;
    if (slot.started)
        audrvVoiceSetPaused(&driver, slot.voice_id, system_paused || paused);
}

void SwitchAudioAdapter::release_voice(ngs::HwVoiceHandle handle, bool drain) {
    if (!initialized || !ngs_slots || handle < 0 || handle >= NGS_MAX_SLOTS)
        return;
    std::lock_guard<std::mutex> vlock(voice_mutex);
    std::lock_guard<std::mutex> dlock(driver_mutex);
    NgsVoiceSlot &slot = ngs_slots[handle];
    if (!slot.allocated || slot.draining)
        return;

    if (drain && slot.started && !slot.individually_paused) {
        bool has_pending = false;
        for (const AudioDriverWaveBuf &wb : slot.wavebufs) {
            if (wb.state != AudioDriverWaveBufState_Free && wb.state != AudioDriverWaveBufState_Done) {
                has_pending = true;
                break;
            }
        }
        if (has_pending) {
            slot.draining = true;
            slot.drain_seq = ++next_drain_seq;
            active_slots = std::max(0, active_slots - 1);
            active_slots_atomic.store(active_slots, std::memory_order_relaxed);
            active_channels = std::max(0, active_channels - slot.channels);
            active_channels_atomic.store(active_channels, std::memory_order_relaxed);
            draining_count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }

    drop_ngs_slot_locked(slot);
}

void SwitchAudioAdapter::release_all_voices() {
    if (!initialized || !ngs_slots)
        return;
    std::lock_guard<std::mutex> vlock(voice_mutex);
    std::lock_guard<std::mutex> dlock(driver_mutex);
    bool dropped = false;
    for (int i = 0; i < NGS_MAX_SLOTS; i++) {
        if (ngs_slots[i].allocated) {
            drop_ngs_slot_locked(ngs_slots[i]);
            dropped = true;
        }
    }
    if (dropped)
        audrvUpdate(&driver);
}

uint32_t SwitchAudioAdapter::get_port_queued_us(AudioOutPort &out_port) {
    return static_cast<SwitchAudioOutPort &>(out_port).queued_us.load(std::memory_order_relaxed);
}

AudioOutPortPtr SwitchAudioAdapter::open_port(int nb_channels, int freq, int nb_sample) {
    if (!initialized)
        return nullptr;

    const int voice = alloc_voice(nb_channels);
    if (voice < 0) {
        LOG_ERROR("No free audren voice available for a new audio port");
        return nullptr;
    }

    auto port = std::make_shared<SwitchAudioOutPort>(*this);
    port->channels = nb_channels;
    port->freq = freq;
    port->len_bytes = nb_sample * nb_channels * static_cast<int>(sizeof(int16_t));
    port->len_microseconds = static_cast<uint64_t>(nb_sample) * 1'000'000ULL / freq;

    port->frames_per_wavebuf = 1;
    if (port->len_microseconds > 0 && port->len_microseconds < SWITCH_COALESCE_BELOW_US) {
        port->frames_per_wavebuf = static_cast<int>(
            (SWITCH_TARGET_WAVEBUF_US + port->len_microseconds - 1) / port->len_microseconds);
    }
    port->wavebuf_microseconds = port->len_microseconds * port->frames_per_wavebuf;

    port->num_slots = SWITCH_NUM_SLOTS;
    port->slot_bytes = align_up(port->len_bytes * port->frames_per_wavebuf, AUDREN_BUFFER_ALIGNMENT);
    port->pool_size = align_up(port->slot_bytes * port->num_slots, AUDREN_MEMPOOL_ALIGNMENT);
    port->pool = memalign(AUDREN_MEMPOOL_ALIGNMENT, port->pool_size);
    if (!port->pool) {
        LOG_ERROR("Failed to allocate {} byte audren mempool for audio port", port->pool_size);
        free_voice(voice);
        return nullptr;
    }
    memset(port->pool, 0, port->pool_size);

    port->wavebufs.assign(port->num_slots, AudioDriverWaveBuf{});
    for (int i = 0; i < port->num_slots; i++) {
        port->wavebufs[i].data_pcm16 = reinterpret_cast<s16 *>(static_cast<u8 *>(port->pool) + i * port->slot_bytes);
        port->wavebufs[i].state = AudioDriverWaveBufState_Free;
    }

    bool init_ok = true;
    {
        std::lock_guard<std::mutex> lock(driver_mutex);
        const int mempool_id = audrvMemPoolAdd(&driver, port->pool, port->pool_size);
        if (mempool_id < 0 || !audrvMemPoolAttach(&driver, mempool_id)) {
            LOG_ERROR("audrvMemPoolAdd/Attach failed for audio port");
            if (mempool_id >= 0) {
                audrvMemPoolRemove(&driver, mempool_id);
                audrvUpdate(&driver);
            }
            free(port->pool);
            port->pool = nullptr;
            init_ok = false;
        } else if (!audrvVoiceInit(&driver, voice, nb_channels, PcmFormat_Int16, freq)) {
            LOG_ERROR("audrvVoiceInit failed (ch={} freq={})", nb_channels, freq);
            audrvMemPoolDetach(&driver, mempool_id);
            pending_pool_releases.push_back({ mempool_id, port->pool });
            port->pool = nullptr;
            audrvUpdate(&driver);
            init_ok = false;
        } else {
            port->mempool_id = mempool_id;
            port->voice_id = voice;
            audrvVoiceSetDestinationMix(&driver, voice, AUDREN_FINAL_MIX_ID);
            audrvVoiceSetPriority(&driver, voice, 0);
            if (nb_channels == 1) {
                // Mono voice fanned out to both output channels.
                audrvVoiceSetMixFactor(&driver, voice, 1.0f, 0, 0);
                audrvVoiceSetMixFactor(&driver, voice, 1.0f, 0, 1);
            } else {
                // Stereo identity mapping.
                audrvVoiceSetMixFactor(&driver, voice, 1.0f, 0, 0);
                audrvVoiceSetMixFactor(&driver, voice, 0.0f, 0, 1);
                audrvVoiceSetMixFactor(&driver, voice, 0.0f, 1, 0);
                audrvVoiceSetMixFactor(&driver, voice, 1.0f, 1, 1);
            }
            audrvVoiceSetVolume(&driver, voice, port->volume);
            voice_started[voice] = 1;
            voice_individually_paused[voice] = 0;
            audrvVoiceSetPaused(&driver, voice, system_paused);
            audrvUpdate(&driver);
        }
    }
    if (!init_ok) {
        free_voice(voice);
        return nullptr;
    }

    LOG_INFO("Audio port opened on voice {}: {} ch @ {} Hz, {} samples, {} per wavebuf ({:.1f}ms), volume {}",
        voice, nb_channels, freq, nb_sample, port->frames_per_wavebuf,
        port->wavebuf_microseconds / 1000.0, port->volume);

    return port;
}

void SwitchAudioAdapter::audio_output(AudioOutPort &out_port, const void *buffer) {
    if (out_port.stopping)
        return;

    auto &port = static_cast<SwitchAudioOutPort &>(out_port);
    if (port.voice_id < 0 || !port.pool)
        return;

    // A Vita port is normally single-producer, but serialize it explicitly so
    // two guest threads can never claim the same reusable wavebuf slot.
    std::lock_guard<std::mutex> submit_lock(port.submit_mutex);

    // The hardware call returns once the previous buffer has played, so filling the
    // whole ring instead lets a guest audio thread run far ahead of the sound.
    const int max_in_flight = std::clamp(
        static_cast<int>((SWITCH_TARGET_QUEUE_US + port.wavebuf_microseconds - 1) / std::max<uint64_t>(port.wavebuf_microseconds, 1)),
        2, port.num_slots);

    // Find a reusable wavebuf slot, applying backpressure until one frees up so
    // the guest is paced by the renderer's consumption rate. Slot states live
    // under driver_mutex, so the wait must use that same lock with the search as
    // its predicate or a wakeup landing in between is lost.
    int last_in_flight = 0;
    const auto find_slot = [&]() -> int {
        // A partly filled wavebuf is still this port's, so keep writing into it.
        if (port.fill_slot >= 0)
            return port.fill_slot;
        int in_flight = 0;
        int free_slot = -1;
        for (int i = 0; i < port.num_slots; i++) {
            const AudioDriverWaveBufState st = port.wavebufs[i].state;
            if (st == AudioDriverWaveBufState_Free || st == AudioDriverWaveBufState_Done) {
                if (free_slot < 0)
                    free_slot = i;
            } else {
                in_flight++;
            }
        }
        last_in_flight = in_flight;
        return in_flight < max_in_flight ? free_slot : -1;
    };

    std::unique_lock<std::mutex> dlock(driver_mutex);
    int slot = find_slot();
    while (slot < 0) {
        if (out_port.stopping)
            return;
        wait_cond.wait_for(dlock, std::chrono::microseconds(port.len_microseconds * 2 + 1000));
        if (out_port.stopping)
            return;
        slot = find_slot();
    }
    void *const slot_base = static_cast<u8 *>(port.pool) + slot * port.slot_bytes;
    void *const dst = static_cast<u8 *>(slot_base) + port.fill_offset;
    memcpy(dst, buffer, out_port.len_bytes);
    armDCacheFlush(dst, out_port.len_bytes);
#ifdef __SWITCH2__
    guest_mix().add(&port, static_cast<const int16_t *>(buffer), port.channels, port.freq,
        out_port.len_bytes / (port.channels * static_cast<int>(sizeof(int16_t))), port.mix_volume);
#endif

    port.submitted_samples += out_port.len_bytes / (port.channels * static_cast<int>(sizeof(int16_t)));
    port.fill_offset += out_port.len_bytes;
    port.fill_count++;
    if (port.fill_count < port.frames_per_wavebuf) {
        // The batch is incomplete, so there is nothing to hand the renderer yet. Pacing the
        // guest once per wavebuf rather than once per buffer is also the slack it needs to
        // mix the rest of the batch.
        port.fill_slot = slot;
        return;
    }

    const size_t filled_bytes = port.fill_offset;
    const int nb_sample = static_cast<int>(filled_bytes) / (port.channels * static_cast<int>(sizeof(int16_t)));
    port.fill_slot = -1;
    port.fill_offset = 0;
    port.fill_count = 0;

    AudioDriverWaveBuf &wb = port.wavebufs[slot];
    wb = AudioDriverWaveBuf{};
    wb.data_pcm16 = static_cast<s16 *>(slot_base);
    wb.size = filled_bytes;
    wb.start_sample_offset = 0;
    wb.end_sample_offset = nb_sample;
    wb.state = AudioDriverWaveBufState_Free;

    if (!audrvVoiceAddWaveBuf(&driver, port.voice_id, &wb)) {
        LOG_WARN("audrvVoiceAddWaveBuf failed for voice {}", port.voice_id);
        return;
    }

    port.queued_us.store(static_cast<uint32_t>((last_in_flight + 1) * port.wavebuf_microseconds), std::memory_order_relaxed);

    // Restart the voice if it stopped after draining its queue.
    if (!audrvVoiceIsPlaying(&driver, port.voice_id) && !system_paused)
        audrvVoiceStart(&driver, port.voice_id);

}

void SwitchAudioAdapter::set_volume(AudioOutPort &out_port, float volume) {
    auto &port = static_cast<SwitchAudioOutPort &>(out_port);
    port.mix_volume = volume;
    if (port.voice_id < 0)
        return;
    std::lock_guard<std::mutex> dlock(driver_mutex);
    audrvVoiceSetVolume(&driver, port.voice_id, volume);
}

int SwitchAudioAdapter::get_rest_sample(AudioOutPort &out_port) {
    auto &port = static_cast<SwitchAudioOutPort &>(out_port);
    if (port.voice_id < 0)
        return 0;
    std::lock_guard<std::mutex> dlock(driver_mutex);
    const uint32_t played_low = audrvVoiceGetPlayedSampleCount(&driver, port.voice_id);
    if (port.played_samples_initialized && played_low < port.last_played_samples)
        port.played_samples_epoch += uint64_t{ 1 } << 32;
    port.played_samples_initialized = true;
    port.last_played_samples = played_low;

    const uint64_t played = port.played_samples_epoch + played_low;
    const uint64_t pending = port.submitted_samples > played ? port.submitted_samples - played : 0;
    return static_cast<int>(std::min<uint64_t>(pending, std::numeric_limits<int>::max()));
}

void SwitchAudioAdapter::switch_state(const bool pause) {
    std::lock_guard<std::mutex> vlock(voice_mutex);
    std::lock_guard<std::mutex> dlock(driver_mutex);
    system_paused = pause;
    for (int i = 0; i < static_cast<int>(voice_used.size()); i++) {
        if (voice_used[i] && voice_started[i])
            audrvVoiceSetPaused(&driver, i, pause || (voice_individually_paused[i] != 0));
    }
    audrvUpdate(&driver);
}

void SwitchAudioAdapter::wake_all_ports() {
    wait_cond.notify_all();
}

void SwitchAudioAdapter::reap_detached_pools() {
    for (auto it = pending_pool_releases.begin(); it != pending_pool_releases.end();) {
        if (driver.in_mempools[it->mempool_id].state != AudioRendererMemPoolState_Detached) {
            ++it;
            continue;
        }
        audrvMemPoolRemove(&driver, it->mempool_id);
        free(it->pool);
        it = pending_pool_releases.erase(it);
    }
}

SwitchAudioOutPort::~SwitchAudioOutPort() {
    if (voice_id >= 0 || mempool_id >= 0) {
        std::lock_guard<std::mutex> dlock(adapter.driver_mutex);
        if (voice_id >= 0) {
            audrvVoiceStop(&adapter.driver, voice_id);
            audrvVoiceDrop(&adapter.driver, voice_id);
            adapter.voice_started[voice_id] = 0;
            adapter.voice_individually_paused[voice_id] = 0;
        }
        if (mempool_id >= 0) {
            audrvMemPoolDetach(&adapter.driver, mempool_id);
            adapter.pending_pool_releases.push_back({ mempool_id, pool });
            pool = nullptr;
        }
        audrvUpdate(&adapter.driver);
    }
    adapter.free_voice(voice_id);
    if (pool) {
        free(pool);
        pool = nullptr;
    }
}
