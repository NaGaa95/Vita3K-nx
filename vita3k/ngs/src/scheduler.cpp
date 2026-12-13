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

#include <ngs/modules/atrac9.h>
#include <ngs/modules/distortion.h>
#include <ngs/modules/equalizer.h>
#include <ngs/modules/filter.h>
#include <ngs/modules/player.h>
#include <ngs/scheduler.h>
#include <ngs/system.h>

#include <kernel/state.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <util/vector_utils.h>
#include <util/log.h>

#include <chrono>
#include <string>

namespace ngs {

namespace {
struct Mat2 {
    float m[2][2] = {};
};

Mat2 mat_mul(const Mat2 &a, const Mat2 &b) {
    Mat2 r;
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++)
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j];
    }
    return r;
}

Mat2 mat_add(const Mat2 &a, const Mat2 &b) {
    Mat2 r;
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++)
            r.m[i][j] = a.m[i][j] + b.m[i][j];
    }
    return r;
}

Mat2 mat_scale(const Mat2 &a, const float s) {
    Mat2 r;
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++)
            r.m[i][j] = a.m[i][j] * s;
    }
    return r;
}

bool mat_finite(const Mat2 &a) {
    return std::isfinite(a.m[0][0]) && std::isfinite(a.m[0][1])
        && std::isfinite(a.m[1][0]) && std::isfinite(a.m[1][1]);
}

bool mat_non_zero(const Mat2 &a) {
    return std::fabs(a.m[0][0]) > 1.0e-7f || std::fabs(a.m[0][1]) > 1.0e-7f
        || std::fabs(a.m[1][0]) > 1.0e-7f || std::fabs(a.m[1][1]) > 1.0e-7f;
}

Mat2 masked_patch_matrix(const Voice *src, const Voice *dst, const float raw[2][2]) {
    Mat2 r;
    std::memcpy(r.m, raw, sizeof(r.m));
    if (src->rack->channels_per_voice == 1) {
        r.m[1][0] = 0.0f;
        r.m[1][1] = 0.0f;
    }
    if (dst->rack->channels_per_voice == 1) {
        r.m[0][1] = 0.0f;
        r.m[1][1] = 0.0f;
    }
    return r;
}

bool is_source_buss(const BussType bt) {
    switch (bt) {
    case BussType::BUSS_SAS_EMULATION:
    case BussType::BUSS_SIMPLE:
    case BussType::BUSS_ATRAC9:
    case BussType::BUSS_SIMPLE_ATRAC9:
    case BussType::BUSS_SCREAM:
    case BussType::BUSS_SCREAM_ATRAC9:
    case BussType::BUSS_NORMAL_PLAYER:
        return true;
    default:
        return false;
    }
}

bool is_linear_passthrough_submix(const MemState &mem, const Voice *voice, std::vector<ModuleData> &datas) {
    if (!voice || !voice->rack || !voice->rack->vdef)
        return false;
    switch (voice->rack->vdef->type) {
    case BussType::BUSS_MIXER:
    case BussType::BUSS_COMPRESSOR:
    case BussType::BUSS_SIDE_CHAIN_COMPRESSOR:
    case BussType::BUSS_DELAY:
    case BussType::BUSS_REVERB:
    case BussType::BUSS_PAUSER:
    case BussType::BUSS_PITCH_SHIFT:
        return true;
    case BussType::BUSS_DISTORTION:
        return datas.size() > 1 ? !DistortionModule::is_active(mem, datas[1]) : true;
    case BussType::BUSS_EQUALIZATION:
        return datas.size() > 1 ? (EqualizerModule::sync_params(mem, datas[1]) == 0) : true;
    default:
        return false;
    }
}

struct SubmixEdge {
    Voice *dest = nullptr;
    Mat2 gain{};
};

struct SubmixRoute {
    Voice *voice = nullptr;
    size_t queue_index = 0;
    bool eligible = false;
    bool resolved = false;
    bool visiting = false;
    Mat2 to_master{};
    std::vector<SubmixEdge> edges;
};

struct PendingHwOp {
    Voice *voice = nullptr;
    VoiceHwState *hw = nullptr;
    HwVoiceHandle handle = INVALID_HW_VOICE;
    uint32_t generation = 0;
    bool produced_pcm16 = false;
    uint32_t frames = 0;
    HwVoiceParams params{};
};

SubmixRoute *find_submix_route(std::vector<SubmixRoute> &routes, const size_t count, const Voice *node) {
    for (size_t i = 0; i < count; i++) {
        if (routes[i].voice == node)
            return &routes[i];
    }
    return nullptr;
}

bool resolve_submix_route(SubmixRoute &entry, Voice *master, std::vector<SubmixRoute> &routes, const size_t count) {
    if (entry.resolved)
        return entry.eligible;
    if (entry.visiting || !entry.eligible) {
        entry.eligible = false;
        entry.resolved = true;
        return false;
    }
    entry.visiting = true;
    Mat2 sum{};
    for (const SubmixEdge &edge : entry.edges) {
        if (edge.dest == master) {
            sum = mat_add(sum, edge.gain);
        } else {
            SubmixRoute *dest_route = find_submix_route(routes, count, edge.dest);
            if (!dest_route || !resolve_submix_route(*dest_route, master, routes, count)) {
                entry.eligible = false;
                entry.visiting = false;
                entry.resolved = true;
                return false;
            }
            const Mat2 composed = mat_mul(edge.gain, dest_route->to_master);
            if (!mat_finite(composed)) {
                entry.eligible = false;
                entry.visiting = false;
                entry.resolved = true;
                return false;
            }
            sum = mat_add(sum, composed);
        }
    }
    entry.to_master = sum;
    entry.visiting = false;
    entry.resolved = true;
    return entry.eligible;
}

bool append_hw_biquad(const BiquadCoefficients &c, const int32_t sample_rate, HwBiquad out_bq[2], uint32_t &count, float &gain_scale) {
    if (!std::isfinite(c.b0) || !std::isfinite(c.b1) || !std::isfinite(c.b2)
        || !std::isfinite(c.a1) || !std::isfinite(c.a2))
        return false;
    if (std::fabs(c.a2) >= 1.0f || std::fabs(c.a1) >= 1.0f + c.a2)
        return false;

    // Exact pole-zero cancellation (e.g. 0 dB shelf/peak) is a no-op and uses no slot.
    if (std::fabs(c.b0 - 1.0f) <= 1.0e-5f && std::fabs(c.b1 - c.a1) <= 1.0e-5f
        && std::fabs(c.b2 - c.a2) <= 1.0e-5f)
        return true;

    const double d0 = -static_cast<double>(c.a1);
    const double d1 = -static_cast<double>(c.a2);
    if (d0 < -2.0 || d0 > 1.99995 || d1 < -2.0 || d1 > 1.99995)
        return false;

    const int32_t q_d0 = std::clamp<int32_t>(static_cast<int32_t>(std::llround(d0 * 16384.0)), -32768, 32767);
    const int32_t q_d1 = std::clamp<int32_t>(static_cast<int32_t>(std::llround(d1 * 16384.0)), -32768, 32767);
    const int32_t den_dc = 16384 - q_d0 - q_d1;
    const int32_t den_nyq = 16384 + q_d0 - q_d1;

    // Exact Jury stability check on the Q2.14 denominator that audren executes.
    if (std::abs(q_d1) >= 16384 || den_dc < 1 || den_nyq < 1) {
        // Sub-30 Hz open HPFs (such as a 20 Hz Q=0.5 default HPF) and near-Nyquist
        // open LPFs quantize to den_dc == 0 or den_nyq == 0 in Q2.14; skip them only
        // when transparent across the audible band (no bass resonance, <0.6 dB at 100 Hz).
        if (sample_rate > 0) {
            auto mag_sq = [&](const double freq_hz) -> double {
                const double w = 2.0 * 3.14159265358979323846 * freq_hz / static_cast<double>(sample_rate);
                const double cw = std::cos(w);
                const double sw = std::sin(w);
                const double c2 = 2.0 * cw * cw - 1.0;
                const double s2 = 2.0 * sw * cw;
                const double nr = static_cast<double>(c.b0) + static_cast<double>(c.b1) * cw + static_cast<double>(c.b2) * c2;
                const double ni = -(static_cast<double>(c.b1) * sw + static_cast<double>(c.b2) * s2);
                const double dr = 1.0 + static_cast<double>(c.a1) * cw + static_cast<double>(c.a2) * c2;
                const double di = -(static_cast<double>(c.a1) * sw + static_cast<double>(c.a2) * s2);
                const double den = dr * dr + di * di;
                return den > 0.0 ? (nr * nr + ni * ni) / den : 0.0;
            };
            const double m40 = mag_sq(40.0);
            const double m100 = mag_sq(100.0);
            const double m200 = mag_sq(200.0);
            const double m1k = mag_sq(1000.0);
            const double m12k = mag_sq(12000.0);
            if (m40 <= 1.1025
                && m100 >= 0.87 && m100 <= 1.1025
                && m200 >= 0.945 && m200 <= 1.055
                && m1k >= 0.945 && m1k <= 1.055
                && m12k >= 0.945 && m12k <= 1.055)
                return true;
        }
        return false;
    }

    if (count >= 2)
        return false;

    const float max_b = std::max({ std::fabs(c.b0), std::fabs(c.b1), std::fabs(c.b2) });
    float num_scale = 1.0f;
    if (max_b > 1.999f) {
        num_scale = max_b / 1.99f;
        if (num_scale > 8.0f)
            return false;
    }

    const double inv = 1.0 / static_cast<double>(num_scale);
    int32_t q_b0 = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(c.b0) * inv * 16384.0)), -32768, 32767);
    int32_t q_b1 = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(c.b1) * inv * 16384.0)), -32768, 32767);
    int32_t q_b2 = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(c.b2) * inv * 16384.0)), -32768, 32767);

    // At low corner frequencies den_dc is only a few LSBs, so independent rounding
    // of numerator and denominator shifts DC/passband gain; match DC within +-2 LSB.
    const double exact_den_dc = 1.0 + static_cast<double>(c.a1) + static_cast<double>(c.a2);
    if (den_dc <= 128 && exact_den_dc > 1.0e-9) {
        const double exact_dc = (static_cast<double>(c.b0) + static_cast<double>(c.b1) + static_cast<double>(c.b2)) / exact_den_dc;
        const int32_t target_sum = static_cast<int32_t>(std::llround(exact_dc * inv * static_cast<double>(den_dc)));
        const int32_t diff = target_sum - (q_b0 + q_b1 + q_b2);
        if (std::abs(diff) <= 2)
            q_b1 = std::clamp<int32_t>(q_b1 + diff, -32768, 32767);
    }

    if (q_b0 == 0 && q_b1 == 0 && q_b2 == 0 && max_b > 1.0e-6f)
        return false;

    out_bq[count].enable = true;
    out_bq[count].num[0] = static_cast<int16_t>(q_b0);
    out_bq[count].num[1] = static_cast<int16_t>(q_b1);
    out_bq[count].num[2] = static_cast<int16_t>(q_b2);
    out_bq[count].den[0] = static_cast<int16_t>(q_d0);
    out_bq[count].den[1] = static_cast<int16_t>(q_d1);
    gain_scale *= num_scale;
    count++;
    return true;
}

bool collect_voice_biquads(const MemState &mem, Voice *voice, std::vector<ModuleData> &datas, const uint32_t active_port_mask, HwBiquad out_bq[2], float &out_gain_scale) {
    out_bq[0] = {};
    out_bq[1] = {};
    out_gain_scale = 1.0f;
    uint32_t count = 0;

    const int32_t sample_rate = voice->rack->system->sample_rate;
    const auto &modules = voice->rack->modules;
    for (size_t i = 0; i < modules.size() && i < datas.size(); i++) {
        if (!modules[i])
            continue;
        const uint32_t id = modules[i]->module_id();
        if (id == 0x5CE2) {
            if (DistortionModule::is_active(mem, datas[i]))
                return false;
        } else if (id == 0x5CE4) {
            if (!FilterModule::sync_params(mem, datas[i]))
                continue;
            const int send = send_output_of(datas[i]);
            if (send >= 0) {
                if ((active_port_mask & (1u << send)) == 0)
                    continue;
                if (active_port_mask != (1u << send))
                    return false;
            }
            const FilterLogicalState *logical = datas[i].get_logical_state<FilterLogicalState>();
            if (!append_hw_biquad(logical->coefficients, sample_rate, out_bq, count, out_gain_scale))
                return false;
        } else if (id == 0x5CEC) {
            const uint32_t mask = EqualizerModule::sync_params(mem, datas[i]);
            if (mask == 0)
                continue;
            const int send = send_output_of(datas[i]);
            if (send >= 0) {
                if ((active_port_mask & (1u << send)) == 0)
                    continue;
                if (active_port_mask != (1u << send))
                    return false;
            }
            const EqualizerLogicalState *logical = datas[i].get_logical_state<EqualizerLogicalState>();
            for (uint32_t band = 0; band < SCE_NGS_MAX_EQ_FILTERS; band++) {
                if ((mask & (1u << band)) && !append_hw_biquad(logical->coefficients[band], sample_rate, out_bq, count, out_gain_scale))
                    return false;
            }
        }
    }
    return true;
}

void release_all_system_hw_voices(const MemState &mem, System *system, HardwareMixer *mixer) {
    if (!system || !mixer)
        return;
    for (Rack *rack : system->racks()) {
        if (!rack)
            continue;
        for (const Ptr<Voice> &vh : rack->voices) {
            Voice *v = vh.get(mem);
            if (!v)
                continue;
            const Voice::HostRef host = v->host_ref();
            const std::lock_guard<std::mutex> guard(*host.mutex);
            if (host.hw->handle != INVALID_HW_VOICE) {
                mixer->release_voice(host.hw->handle, false);
                host.hw->handle = INVALID_HW_VOICE;
            }
        }
    }
}
} // namespace

struct SchedulerScratch {
    std::vector<Voice *> queue_copy;
    std::vector<Voice::HostRef> host_refs;
    std::vector<Voice *> implicit_sources;
    std::vector<SubmixRoute> submix_routes;
    std::vector<PendingHwOp> hw_ops;
    std::vector<PendingHwOp *> failed_ops;
};

VoiceScheduler::VoiceScheduler() = default;
VoiceScheduler::~VoiceScheduler() = default;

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
        VoiceHwState &hw = voice->hw_state();
        if (hw.handle != INVALID_HW_VOICE && voice->rack && voice->rack->system) {
            if (HardwareMixer *mixer = voice->rack->system->hw_mixer())
                mixer->set_voice_paused(hw.handle, true);
        }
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
    VoiceHwState &hw = voice->hw_state();
    if (hw.handle != INVALID_HW_VOICE && voice->rack && voice->rack->system) {
        if (HardwareMixer *mixer = voice->rack->system->hw_mixer())
            mixer->set_voice_paused(hw.handle, false);
    }

    return true;
}

bool VoiceScheduler::stop(const MemState &mem, Voice *voice) {
    const std::lock_guard<std::recursive_mutex> guard(mutex);
    if (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING)
        return false;

    VoiceHwState &hw = voice->hw_state();
    if (hw.handle != INVALID_HW_VOICE && voice->rack && voice->rack->system) {
        if (HardwareMixer *mixer = voice->rack->system->hw_mixer())
            mixer->release_voice(hw.handle, false);
        hw.handle = INVALID_HW_VOICE;
    }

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

void VoiceScheduler::update(KernelState &kern, MemState &mem, const SceUID thread_id) {
    std::unique_lock<std::recursive_mutex> scheduler_lock(mutex);
    is_updating = true;
    updating_thread = thread_id;

    if (!scratch)
        scratch = std::make_unique<SchedulerScratch>();

    // Reuse scratch buffers across ticks to avoid per-update heap churn.
    std::vector<ngs::Voice *> &queue_copy = scratch->queue_copy;
    queue_copy.assign(queue.begin(), queue.end());
    std::vector<Voice::HostRef> &host_refs = scratch->host_refs;
    host_refs.resize(queue_copy.size());

    // Fetch each voice's host state once, clear previous software inputs, and locate the master buss.
    ngs::Voice *sole_master = nullptr;
    ngs::Voice *implicit_master = nullptr;
    ngs::System *active_system = nullptr;
    {
        ngs::Voice *master = nullptr;
        bool several_masters = false;
        for (size_t idx = 0; idx < queue_copy.size(); idx++) {
            ngs::Voice *voice = queue_copy[idx];
            const Voice::HostRef host = voice->host_ref();
            host_refs[idx] = host;
            if (host.hw->has_sw_input) {
                voice->inputs.reset_inputs();
                host.hw->has_sw_input = false;
            }
            if (!active_system && voice->rack)
                active_system = voice->rack->system;
            if (voice->rack->vdef && voice->rack->vdef->type == BussType::BUSS_MASTER) {
                if (master)
                    several_masters = true;
                master = voice;
            }
        }
        if (master && !several_masters)
            sole_master = master;

        bool master_has_explicit_source = false;
        if (sole_master) {
            for (size_t idx = 0; idx < queue_copy.size() && !master_has_explicit_source; idx++) {
                if (queue_copy[idx] == master)
                    continue;
                for (const auto &patches : *host_refs[idx].patches) {
                    for (const auto &patch_ptr : patches) {
                        if (!patch_ptr)
                            continue;
                        const Patch *patch = patch_ptr.get(mem);
                        if (patch && patch->is_active() && patch->dest.get(mem) == master) {
                            master_has_explicit_source = true;
                            break;
                        }
                    }
                    if (master_has_explicit_source)
                        break;
                }
            }
        }

        if (sole_master && !master_has_explicit_source)
            implicit_master = sole_master;
    }

    // Only fed submixes may fall back: games also mute voices by disconnecting them.
    std::vector<ngs::Voice *> &implicit_sources = scratch->implicit_sources;
    implicit_sources.clear();
    if (implicit_master) {
        std::unordered_map<ngs::Voice *, uint32_t> incoming_count;
        std::unordered_set<ngs::Voice *> has_outgoing;

        for (size_t idx = 0; idx < queue_copy.size(); idx++) {
            ngs::Voice *voice = queue_copy[idx];
            for (const auto &patches : *host_refs[idx].patches) {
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

        const auto it = std::ranges::find(queue_copy, implicit_master);
        if (it != queue_copy.end()) {
            const size_t pos = static_cast<size_t>(it - queue_copy.begin());
            const Voice::HostRef master_ref = host_refs[pos];
            queue_copy.erase(it);
            host_refs.erase(host_refs.begin() + static_cast<std::ptrdiff_t>(pos));
            queue_copy.push_back(implicit_master);
            host_refs.push_back(master_ref);
        }
    }

    HardwareMixer *hw_mixer = active_system ? active_system->hw_mixer() : nullptr;
    float hw_mix_volume = 1.0f;
    uint32_t hw_lead_in_us = 25000u;
    const bool hw_system_active = hw_mixer && hw_mixer->available() && sole_master
        && !sole_master->is_paused && (sole_master->state == VOICE_STATE_ACTIVE || sole_master->state == VOICE_STATE_FINALIZING)
        && active_system->sample_rate > 0
        && static_cast<int64_t>(active_system->granularity) * 1000 >= static_cast<int64_t>(active_system->sample_rate) * 5
        && active_system->query_hw_passthrough(hw_mix_volume, hw_lead_in_us);

    if (hw_was_active && !hw_system_active) {
        release_all_system_hw_voices(mem, active_system, hw_mixer);
    }
    hw_was_active = hw_system_active;

    // Pre-collapse linear submix busses to master once per tick using a flat reusable table
    // so each source voice only needs a single-hop lookup and never nests voice mutexes.
    std::vector<SubmixRoute> &submix_routes = scratch->submix_routes;
    size_t submix_count = 0;
    if (hw_system_active) {
        for (size_t idx = 0; idx < queue_copy.size(); idx++) {
            Voice *voice = queue_copy[idx];
            if (voice == sole_master || voice->is_paused
                || (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING)
                || !voice->rack || !voice->rack->vdef)
                continue;
            if (is_source_buss(voice->rack->vdef->type))
                continue;
            if (submix_count == submix_routes.size())
                submix_routes.emplace_back();
            SubmixRoute &route = submix_routes[submix_count++];
            route.voice = voice;
            route.queue_index = idx;
            route.eligible = false;
            route.resolved = false;
            route.visiting = false;
            route.to_master = {};
            route.edges.clear();
        }
        for (size_t s = 0; s < submix_count; s++) {
            SubmixRoute &route = submix_routes[s];
            Voice *voice = route.voice;
            const Voice::HostRef &sub_host = host_refs[route.queue_index];
            const std::lock_guard<std::mutex> sub_lock(*sub_host.mutex);
            route.eligible = is_linear_passthrough_submix(mem, voice, *sub_host.datas);
            if (!route.eligible)
                continue;

            bool has_explicit = false;
            const Voice::PatchTable &pt = *sub_host.patches;
            for (const Ptr<Patch> &pp : pt[0]) {
                const Patch *p = pp ? pp.get(mem) : nullptr;
                if (!p || !p->is_active() || p->dest_index != 0)
                    continue;
                Voice *dest = p->dest.get(mem);
                if (!dest || dest->is_paused || (dest->state != VOICE_STATE_ACTIVE && dest->state != VOICE_STATE_FINALIZING))
                    continue;
                if (dest != sole_master && !find_submix_route(submix_routes, submix_count, dest)) {
                    if (std::ranges::contains(queue_copy, dest)) {
                        route.eligible = false;
                        break;
                    }
                    continue;
                }
                const Mat2 gain = masked_patch_matrix(voice, dest, p->volume_matrix);
                if (!mat_finite(gain)) {
                    route.eligible = false;
                    break;
                }
                if (mat_non_zero(gain)) {
                    route.edges.push_back({ dest, gain });
                    has_explicit = true;
                }
            }
            if (route.eligible && !has_explicit && implicit_master && std::ranges::contains(implicit_sources, voice)) {
                const Mat2 gain = masked_patch_matrix(voice, implicit_master, voice->implicit_volume_matrix);
                if (!mat_finite(gain))
                    route.eligible = false;
                else if (mat_non_zero(gain))
                    route.edges.push_back({ implicit_master, gain });
            }
        }
        for (size_t s = 0; s < submix_count; s++)
            resolve_submix_route(submix_routes[s], sole_master, submix_routes, submix_count);
    }

    std::vector<PendingHwOp> &hw_ops = scratch->hw_ops;
    hw_ops.clear();

    for (size_t idx = 0; idx < queue_copy.size(); idx++) {
        ngs::Voice *voice = queue_copy[idx];
        const Voice::HostRef &host = host_refs[idx];
        // Modify the state, in peace....
        std::unique_lock<std::mutex> voice_lock(*host.mutex);
        if (voice->is_paused || (voice->state != VOICE_STATE_ACTIVE && voice->state != VOICE_STATE_FINALIZING))
            continue;

        const uint32_t generation = voice->state_generation;
        memset(voice->products, 0, sizeof(voice->products));

        VoiceHwState &hw = *host.hw;
        hw.tick_use_hw = false;
        hw.tick_produced_pcm16 = false;
        hw.tick_pcm16_frames = 0;
        hw.tick_pcm16_channels = 0;
        hw.tick_step = 1.0;

        Mat2 hw_total_gain{};
        HwVoiceParams hw_params{};
        std::vector<ModuleData> &datas = *host.datas;
        const bool can_route_to_master = implicit_master && std::ranges::contains(implicit_sources, voice);

        if (hw_system_active && voice->rack && voice->rack->vdef && is_source_buss(voice->rack->vdef->type)
            && !voice->rack->modules.empty() && voice->rack->modules[0]) {
            double step = 1.0;
            const uint32_t src_mod_id = voice->rack->modules[0]->module_id();
            const bool src_ok = (src_mod_id == 0x5CAA) ? Atrac9Module::can_offload_hw(mem, datas[0], step)
                : (src_mod_id == 0x5CE6)               ? PlayerModule::can_offload_hw(mem, datas[0], step)
                                                       : false;
            bool route_ok = src_ok;
            uint32_t active_port_mask = 0;
            if (route_ok) {
                const Voice::PatchTable &pt = *host.patches;
                const uint32_t out_count = std::min<uint32_t>(voice->rack->vdef->output_count, MAX_VOICE_OUTPUT);
                for (uint32_t port = 0; port < out_count && route_ok; port++) {
                    Mat2 port_gain{};
                    bool delivered_explicit = false;
                    for (const Ptr<Patch> &pp : pt[port]) {
                        const Patch *p = pp ? pp.get(mem) : nullptr;
                        if (!p || !p->is_active() || p->dest_index != 0)
                            continue;
                        Voice *dest = p->dest.get(mem);
                        if (!dest || dest->is_paused || (dest->state != VOICE_STATE_ACTIVE && dest->state != VOICE_STATE_FINALIZING))
                            continue;
                        const Mat2 edge = masked_patch_matrix(voice, dest, p->volume_matrix);
                        if (!mat_finite(edge)) {
                            route_ok = false;
                            break;
                        }
                        if (!mat_non_zero(edge))
                            continue;
                        if (dest == sole_master) {
                            port_gain = mat_add(port_gain, edge);
                            delivered_explicit = true;
                        } else {
                            const SubmixRoute *sub = find_submix_route(submix_routes, submix_count, dest);
                            if (!sub) {
                                if (std::ranges::contains(queue_copy, dest)) {
                                    route_ok = false;
                                    break;
                                }
                                continue;
                            }
                            if (!sub->eligible) {
                                route_ok = false;
                                break;
                            }
                            const Mat2 composed = mat_mul(edge, sub->to_master);
                            if (!mat_finite(composed)) {
                                route_ok = false;
                                break;
                            }
                            port_gain = mat_add(port_gain, composed);
                            delivered_explicit = true;
                        }
                    }
                    if (route_ok && !delivered_explicit && can_route_to_master && port == 0) {
                        const Mat2 edge = masked_patch_matrix(voice, implicit_master, voice->implicit_volume_matrix);
                        if (!mat_finite(edge))
                            route_ok = false;
                        else
                            port_gain = mat_add(port_gain, edge);
                    }
                    if (route_ok && mat_non_zero(port_gain)) {
                        active_port_mask |= 1u << port;
                        hw_total_gain = mat_add(hw_total_gain, port_gain);
                    }
                }
            }

            float biquad_gain_scale = 1.0f;
            if (route_ok && !collect_voice_biquads(mem, voice, datas, active_port_mask, hw_params.biquads, biquad_gain_scale))
                route_ok = false;

            if (route_ok) {
                hw_total_gain = mat_scale(hw_total_gain, biquad_gain_scale);
                if (!mat_finite(hw_total_gain))
                    route_ok = false;
            }

            if (route_ok) {
                const bool need_slot = (hw.handle == INVALID_HW_VOICE) && mat_non_zero(hw_total_gain);
                const int need_ch = (voice->rack->channels_per_voice == 1) ? 1 : 2;
                if (!need_slot || hw_mixer->has_capacity(need_ch)) {
                    hw.tick_use_hw = true;
                    hw.tick_step = step;
                }
            }
        }

        if (!hw.tick_use_hw && hw.handle != INVALID_HW_VOICE && hw_mixer) {
            hw_mixer->release_voice(hw.handle, hw_system_active);
            hw.handle = INVALID_HW_VOICE;
        }

        bool finished = false;
        bool aborted_by_callback = false;
        uint32_t finished_module = 0;

        for (size_t i = 0; i < voice->rack->modules.size(); i++) {
            if (voice->rack->modules[i]) {
                const bool module_finished = voice->rack->modules[i]->process(kern, mem, thread_id, datas[i], scheduler_lock, voice_lock);
                if (voice->state_generation != generation || voice->is_paused) {
                    finished = false;
                    aborted_by_callback = true;
                    memset(voice->products, 0, sizeof(voice->products));
                    break;
                }
                if (module_finished) {
                    finished = true;
                    finished_module = voice->rack->modules[i]->module_id();
                }
            }
        }

        if (hw.tick_use_hw) {
            hw.tick_use_hw = false;
            if (!aborted_by_callback && hw_mixer) {
                const int mix_ch = hw.tick_produced_pcm16 ? hw.tick_pcm16_channels : hw.channels;
                hw_params.pitch = static_cast<float>(hw.tick_step);
                hw_params.volume = hw_mix_volume;
                if (mix_ch == 1) {
                    hw_params.mix[0][0] = hw_total_gain.m[0][0] + hw_total_gain.m[1][0];
                    hw_params.mix[0][1] = hw_total_gain.m[0][1] + hw_total_gain.m[1][1];
                    hw_params.mix[1][0] = 0.0f;
                    hw_params.mix[1][1] = 0.0f;
                } else {
                    std::memcpy(hw_params.mix, hw_total_gain.m, sizeof(hw_params.mix));
                }

                if (hw.tick_produced_pcm16 && hw.tick_pcm16_frames > 0) {
                    if (hw.handle != INVALID_HW_VOICE
                        && (hw.channels != hw.tick_pcm16_channels || hw.sample_rate != active_system->sample_rate)) {
                        hw_mixer->release_voice(hw.handle, true);
                        hw.handle = INVALID_HW_VOICE;
                    }
                    if (hw.handle == INVALID_HW_VOICE && mat_non_zero(hw_total_gain)) {
                        hw.handle = hw_mixer->acquire_voice(hw.tick_pcm16_channels, active_system->sample_rate, hw_params);
                        if (hw.handle != INVALID_HW_VOICE) {
                            hw.channels = hw.tick_pcm16_channels;
                            hw.sample_rate = active_system->sample_rate;
                        }
                    }
                    if (hw.handle != INVALID_HW_VOICE) {
                        if (finished) {
                            if (!hw_mixer->submit_voice(hw.handle, hw.tick_pcm16.data(), hw.tick_pcm16_frames, hw_params, hw_lead_in_us)) {
                                hw_mixer->release_voice(hw.handle, true);
                                hw.handle = INVALID_HW_VOICE;
                            }
                        } else {
                            hw_ops.push_back({ voice, &hw, hw.handle, generation, true, hw.tick_pcm16_frames, hw_params });
                        }
                    }
                } else if (hw.handle != INVALID_HW_VOICE) {
                    if (finished)
                        hw_mixer->update_voice(hw.handle, hw_params);
                    else
                        hw_ops.push_back({ voice, &hw, hw.handle, generation, false, 0, hw_params });
                }
            }
            if (finished && hw.handle != INVALID_HW_VOICE && hw_mixer) {
                hw_mixer->release_voice(hw.handle, true);
                hw.handle = INVALID_HW_VOICE;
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

        for (size_t i = 0; i < voice->rack->vdef->output_count; i++) {
            if (voice->products[i].data) {
                const bool delivered = deliver_data(mem, queue_copy, voice, static_cast<uint8_t>(i), voice->products[i]);

                if (!delivered && can_route_to_master && i == 0)
                    deliver_data_to_master(mem, implicit_master, voice, voice->products[i]);
            }
        }

        voice->frame_count++;
    }

    if (hw_mixer && !hw_ops.empty()) {
        std::vector<PendingHwOp *> &failed_ops = scratch->failed_ops;
        failed_ops.clear();
        hw_mixer->begin_batch();
        for (PendingHwOp &op : hw_ops) {
            if (op.voice->state_generation != op.generation || op.voice->is_paused || op.hw->handle != op.handle)
                continue;
            if (op.produced_pcm16) {
                if (!hw_mixer->submit_voice(op.handle, op.hw->tick_pcm16.data(), op.frames, op.params, hw_lead_in_us))
                    failed_ops.push_back(&op);
            } else {
                hw_mixer->update_voice(op.handle, op.params);
            }
        }
        hw_mixer->end_batch();
        for (PendingHwOp *op : failed_ops) {
            const std::lock_guard<std::mutex> guard(op->voice->mutex());
            if (op->hw->handle == op->handle) {
                hw_mixer->release_voice(op->handle, true);
                op->hw->handle = INVALID_HW_VOICE;
            }
        }
    }

    const size_t pending_count = operations_pending.size();
    for (size_t i = 0; i < pending_count && !operations_pending.empty(); ++i) {
        const OperationPending op = operations_pending.front();
        operations_pending.pop();

        switch (op.type) {
        case PendingType::ReleaseRack: {
            if (!op.system || !std::ranges::contains(op.system->racks(), op.release_data.rack))
                break;
            const bool has_callback = op.release_data.callback != 0;
            const SceNgsCallbackInfo info = has_callback ? op.release_data.rack->release_callback_info(mem) : SceNgsCallbackInfo{};
            release_rack(*op.release_data.state, mem, op.system, op.release_data.rack);
            if (has_callback) {
                scheduler_lock.unlock();
                invoke_callback(kern, mem, thread_id, Ptr<void>(op.release_data.callback), info);
                scheduler_lock.lock();
            }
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

    // Drain any synchronous rack releases deferred by callbacks fired above before update() returns.
    if (!operations_pending.empty()) {
        std::vector<OperationPending> deferred_sync_releases;
        const size_t tail_count = operations_pending.size();
        for (size_t i = 0; i < tail_count; ++i) {
            const OperationPending op = operations_pending.front();
            operations_pending.pop();
            if (op.type == PendingType::ReleaseRack && op.release_data.callback == 0)
                deferred_sync_releases.push_back(op);
            else
                operations_pending.push(op);
        }
        for (const OperationPending &op : deferred_sync_releases) {
            if (op.system && std::ranges::contains(op.system->racks(), op.release_data.rack))
                release_rack(*op.release_data.state, mem, op.system, op.release_data.rack);
        }
    }

    census();

    updating_thread = 0;
    is_updating = false;
    condvar.notify_all();
}

// Diagnostic (a game whose sound fades out for good the longer it plays, Tearaway:
// a December 2026 log showed all 36 voices playing, none finishing, and the game
// asking each one ~150 times a second whether it was done; ModuleData::starved now
// ends a voice left on an empty buffer): once a second, which queued voices are finishing (keyed off) and since when; every
// 30 s one log line with how many voices play (and wait on an empty buffer), how
// many finish, how many have been finishing for over 10 s, with the modules of the
// first such voice, and how many were ended after waiting. Only the
// voices queued now are read (the table is made again from them each time), so a
// voice released since is never touched.
void VoiceScheduler::census() {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next_sample{}, next_report{};
    static std::unordered_map<const ngs::Voice *, Clock::time_point> finalizing_since;
    static size_t reports = 0;
    const Clock::time_point now = Clock::now();
    if (now < next_sample)
        return;
    next_sample = now + std::chrono::seconds(1);

    std::unordered_map<const ngs::Voice *, Clock::time_point> still;
    size_t active = 0, waiting = 0, finalizing = 0, stuck = 0;
    const ngs::Voice *first_stuck = nullptr;
    for (ngs::Voice *voice : queue) {
        if (voice->state == VOICE_STATE_ACTIVE) {
            active++;
            if (std::ranges::any_of(voice->datas(), [](const ModuleData &module_data) { return module_data.starved_updates > 0; }))
                waiting++;
        } else if (voice->state == VOICE_STATE_FINALIZING) {
            finalizing++;
            const auto known = finalizing_since.find(voice);
            const Clock::time_point since = known != finalizing_since.end() ? known->second : now;
            still.emplace(voice, since);
            if (now - since >= std::chrono::seconds(10)) {
                stuck++;
                if (!first_stuck)
                    first_stuck = voice;
            }
        }
    }
    finalizing_since = std::move(still);

    if (now < next_report || (active == 0 && finalizing == 0))
        return;
    next_report = now + std::chrono::seconds(30);
    std::string modules;
    if (first_stuck && first_stuck->rack) {
        for (const auto &module : first_stuck->rack->modules)
            if (module)
                modules += fmt::format("{}{:X}", modules.empty() ? "" : " ", module->module_id());
    }
    if (reports++ < 240)
        LOG_INFO("NGS voices: {} playing ({} waiting on an empty buffer), {} finishing ({} for over 10 s{}); {} ended after a second on an empty buffer",
            active, waiting, finalizing, stuck, first_stuck ? fmt::format("; the first one's modules: {}", modules) : std::string(),
            starved_voice_ends.load(std::memory_order_relaxed));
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
