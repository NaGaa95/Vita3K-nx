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

#include <ngs/modules/envelope.h>

#include <algorithm>
#include <cmath>

namespace ngs {

static float point_amplitude(const SceNgsEnvelopeParams *params, const int32_t index) {
    const int32_t count = static_cast<int32_t>(std::min<uint32_t>(params->uNumPoints, SCE_NGS_ENVELOPE_MAX_POINTS));
    if (count == 0)
        return 1.0f;
    const int32_t clamped = std::clamp(index, 0, count - 1);
    const float amp = params->envelopePoints[clamped].fAmplitude;
    return std::isfinite(amp) ? std::clamp(amp, 0.0f, 16.0f) : 1.0f;
}

static void restart_envelope(EnvelopeLogicalState *logical) {
    logical->position_in_segment_ms = 0.0;
    logical->total_position_ms = 0.0;
    logical->current_point = 0;
    logical->releasing = false;
}

// A rewritten point set reshapes the envelope at the voice's current time; only
// starting the voice rewinds it. Restarting on every write kept Gundam Breaker 3's
// music from ever fading out. From Vita3K-Plus (nckstwrt).
void EnvelopeModule::on_param_change(const MemState &mem, ModuleData &data) {
}

void EnvelopeModule::on_state_change(const MemState &mem, ModuleData &data, const VoiceState previous) {
    if (data.parent->state == VOICE_STATE_ACTIVE && previous == VOICE_STATE_AVAILABLE)
        restart_envelope(data.get_logical_state<EnvelopeLogicalState>());
}

bool EnvelopeModule::can_release(const MemState &mem, ModuleData &data) {
    if (data.is_bypassed)
        return false;
    const SceNgsEnvelopeParams *params = data.get_parameters<SceNgsEnvelopeParams>(mem);
    return params && params->desc.id == SCE_NGS_ENVELOPE_PARAMS_STRUCT_ID && params->uNumPoints > 0;
}

bool EnvelopeModule::process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) {
    const bool finalizing = data.parent->state == VOICE_STATE_FINALIZING;
    if (data.is_bypassed)
        return finalizing;

    const SceNgsEnvelopeParams *params = data.get_parameters<SceNgsEnvelopeParams>(mem);
    if (!params)
        return finalizing;

    if (params->desc.id != SCE_NGS_ENVELOPE_PARAMS_STRUCT_ID) {
        return finalizing;
    }

    const int32_t point_count = static_cast<int32_t>(std::min<uint32_t>(params->uNumPoints, SCE_NGS_ENVELOPE_MAX_POINTS));
    if (point_count == 0)
        return finalizing;

    Voice *voice = data.parent;
    const int32_t granularity = voice->rack->system->granularity;
    const int32_t sample_rate = voice->rack->system->sample_rate;
    if (granularity <= 0 || sample_rate <= 0)
        return false;

    float *signal = nullptr;
    if (voice->products[0].data)
        signal = reinterpret_cast<float *>(voice->products[0].data);
    else if (!voice->inputs.inputs.empty())
        signal = reinterpret_cast<float *>(voice->inputs.inputs[0].data());

    EnvelopeLogicalState *logical = data.get_logical_state<EnvelopeLogicalState>();
    SceNgsEnvelopeStates *state = data.get_state<SceNgsEnvelopeStates>();

    const double tick_ms = static_cast<double>(granularity) * 1000.0 / static_cast<double>(sample_rate);

    const auto height_at_current = [&]() -> float {
        if (logical->current_point >= point_count - 1)
            return point_amplitude(params, point_count - 1);
        const float from = point_amplitude(params, logical->current_point);
        const float to = point_amplitude(params, logical->current_point + 1);
        const double seg_ms = std::max<double>(params->envelopePoints[logical->current_point].uMsecsToNextPoint, 0.0);
        if (seg_ms <= 0.0)
            return to;
        double t = std::clamp(logical->position_in_segment_ms / seg_ms, 0.0, 1.0);
        if (params->envelopePoints[logical->current_point].eCurveType == SCE_NGS_ENVELOPE_CURVED)
            t = t * t * (3.0 - 2.0 * t);
        return static_cast<float>(from + (to - from) * t);
    };

    const bool keyed_off = voice->is_keyed_off || voice->state == VOICE_STATE_FINALIZING;
    if (!logical->releasing && keyed_off) {
        const float from = height_at_current();
        logical->releasing = true;
        logical->release_height = from;
        logical->release_start_height = from;
        logical->release_position_ms = 0.0;
    }
    const float start_gain = logical->releasing ? logical->release_height : height_at_current();

    float end_gain;
    bool terminate = false;
    if (logical->releasing) {
        logical->release_position_ms += tick_ms;
        const double rel_ms = std::max<double>(params->uReleaseMsecs, 0.0);
        const double t = rel_ms <= 0.0 ? 1.0 : std::clamp(logical->release_position_ms / rel_ms, 0.0, 1.0);
        end_gain = static_cast<float>(logical->release_start_height * (1.0 - t));
        logical->release_height = end_gain;
    } else {
        logical->position_in_segment_ms += tick_ms;
        logical->total_position_ms += tick_ms;
        int advances = 0;
        while (logical->current_point < point_count - 1 && advances++ < point_count * 2) {
            const double seg_ms = std::max<double>(params->envelopePoints[logical->current_point].uMsecsToNextPoint, 0.0);
            if (logical->position_in_segment_ms < seg_ms)
                break;
            logical->position_in_segment_ms -= seg_ms;
            logical->current_point++;
            const int32_t loop_end = params->nLoopEnd;
            const int32_t loop_start = static_cast<int32_t>(params->uLoopStart);
            if (loop_end >= 0 && loop_end < point_count && loop_start >= 0 && loop_start <= loop_end
                && logical->current_point > loop_end) {
                logical->current_point = loop_start;
                double cycle_ms = 0.0;
                for (int32_t i = loop_start; i <= loop_end; ++i)
                    cycle_ms += params->envelopePoints[i].uMsecsToNextPoint;
                if (cycle_ms == 0.0) {
                    logical->position_in_segment_ms = 0.0;
                    break;
                }
                logical->position_in_segment_ms = std::fmod(logical->position_in_segment_ms, cycle_ms);
            }
        }
        end_gain = height_at_current();
        if (logical->current_point >= point_count - 1) {
            const bool timed = params->nLoopEnd == SCE_NGS_ENVELOPE_NO_LOOP_TERMINATE || params->nLoopEnd == SCE_NGS_ENVELOPE_NO_LOOP_RELEASE;
            if (timed && logical->position_in_segment_ms >= static_cast<double>(params->envelopePoints[point_count - 1].uMsecsToNextPoint)) {
                if (params->nLoopEnd == SCE_NGS_ENVELOPE_NO_LOOP_TERMINATE) {
                    terminate = true;
                } else {
                    logical->releasing = true;
                    logical->release_height = end_gain;
                    logical->release_start_height = end_gain;
                    logical->release_position_ms = 0.0;
                    voice->rack->system->voice_scheduler().off(mem, voice);
                }
            }
        }
    }

    if (state) {
        state->fCurrentHeight = end_gain;
        state->fPosition = static_cast<float>(logical->releasing ? logical->release_position_ms : logical->total_position_ms);
        state->fReleaseScale = logical->releasing ? logical->release_start_height : 1.0f;
        state->nCurrentPoint = logical->current_point;
        state->nReleasing = logical->releasing ? 1 : 0;
    }

    VoiceHwState &hw = data.hw_state();
    if (hw.tick_use_hw) {
        if (hw.tick_produced_pcm16 && hw.tick_pcm16_frames > 0) {
            const uint32_t frames = hw.tick_pcm16_frames;
            const uint32_t ch = static_cast<uint32_t>(hw.tick_pcm16_channels);
            int16_t *pcm = hw.tick_pcm16.data();
            const size_t total = static_cast<size_t>(frames) * ch;
            if (std::fabs(start_gain - 1.0f) <= 1.0e-5f && std::fabs(end_gain - 1.0f) <= 1.0e-5f) {
                // Unity gain.
            } else if (start_gain <= 1.0e-6f && end_gain <= 1.0e-6f) {
                std::fill_n(pcm, total, int16_t{ 0 });
            } else if (std::fabs(end_gain - start_gain) <= 1.0e-5f) {
                if (start_gain <= 1.0f) {
                    const int32_t g_q15 = static_cast<int32_t>(start_gain * 32768.0f + 0.5f);
                    for (size_t i = 0; i < total; i++)
                        pcm[i] = static_cast<int16_t>((static_cast<int32_t>(pcm[i]) * g_q15) >> 15);
                } else {
                    const float g = start_gain;
                    for (size_t i = 0; i < total; i++)
                        pcm[i] = static_cast<int16_t>(std::clamp<int32_t>(static_cast<int32_t>(pcm[i] * g), -32768, 32767));
                }
            } else if (start_gain <= 1.0f && end_gain <= 1.0f) {
                const float step = (end_gain - start_gain) / static_cast<float>(frames);
                float gain = start_gain;
                if (ch == 1) {
                    for (uint32_t f = 0; f < frames; f++) {
                        const int32_t g_q15 = static_cast<int32_t>(gain * 32768.0f);
                        pcm[f] = static_cast<int16_t>((static_cast<int32_t>(pcm[f]) * g_q15) >> 15);
                        gain += step;
                    }
                } else {
                    for (uint32_t f = 0; f < frames; f++) {
                        const int32_t g_q15 = static_cast<int32_t>(gain * 32768.0f);
                        pcm[f * 2 + 0] = static_cast<int16_t>((static_cast<int32_t>(pcm[f * 2 + 0]) * g_q15) >> 15);
                        pcm[f * 2 + 1] = static_cast<int16_t>((static_cast<int32_t>(pcm[f * 2 + 1]) * g_q15) >> 15);
                        gain += step;
                    }
                }
            } else {
                const float step = (end_gain - start_gain) / static_cast<float>(frames);
                float gain = start_gain;
                if (ch == 1) {
                    for (uint32_t f = 0; f < frames; f++) {
                        pcm[f] = static_cast<int16_t>(std::clamp<int32_t>(static_cast<int32_t>(pcm[f] * gain), -32768, 32767));
                        gain += step;
                    }
                } else {
                    for (uint32_t f = 0; f < frames; f++) {
                        pcm[f * 2 + 0] = static_cast<int16_t>(std::clamp<int32_t>(static_cast<int32_t>(pcm[f * 2 + 0] * gain), -32768, 32767));
                        pcm[f * 2 + 1] = static_cast<int16_t>(std::clamp<int32_t>(static_cast<int32_t>(pcm[f * 2 + 1] * gain), -32768, 32767));
                        gain += step;
                    }
                }
            }
        }
    } else if (signal) {
        const float step = (end_gain - start_gain) / static_cast<float>(granularity);
        float gain = start_gain;
        for (int32_t frame = 0; frame < granularity; frame++) {
            signal[frame * 2 + 0] *= gain;
            signal[frame * 2 + 1] *= gain;
            gain += step;
        }
    }

    if (terminate) {
        return true;
    }

    if (logical->releasing && logical->release_position_ms >= std::max<double>(params->uReleaseMsecs, 0.0)) {
        return true;
    }

    return false;
}
} // namespace ngs
