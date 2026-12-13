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

#include <ngs/modules/player.h>
#include <util/log.h>

#include <atomic>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ngs {

// An empty buffer that nothing follows ends a sound. Empty buffers that lead to each other are a stream that
// the game has yet to fill.
static bool chain_ends_empty(const SceNgsPlayerParams &params, int index) {
    for (int visited = 0; visited < SCE_NGS_PLAYER_MAX_BUFFERS; ++visited) {
        if (index < 0 || index >= SCE_NGS_PLAYER_MAX_BUFFERS)
            return true;
        if (params.buffer_params[index].bytes_count != 0)
            return false;
        index = params.buffer_params[index].next_buffer_index;
    }
    return false;
}

static bool has_playable_buffer(const SceNgsPlayerParams &params, int index) {
    for (int visited = 0; visited < SCE_NGS_PLAYER_MAX_BUFFERS; ++visited) {
        if (index < 0 || index >= SCE_NGS_PLAYER_MAX_BUFFERS)
            return false;
        const auto &buffer = params.buffer_params[index];
        if (!buffer.buffer || buffer.bytes_count < 0)
            return false;
        if (buffer.bytes_count > 0)
            return true;
        if (buffer.loop_count != 0)
            return false;
        index = buffer.next_buffer_index;
    }
    return false;
}

std::unique_ptr<ModuleLogicalState> PlayerModule::create_logical_state() const {
    return std::make_unique<PlayerLogicalState>();
}

std::unique_ptr<ModuleRuntimeState> PlayerModule::create_runtime_state() const {
    return std::make_unique<PlayerRuntimeState>();
}

void PlayerModule::on_state_change(const MemState &mem, ModuleData &data, const VoiceState previous) {
    SceNgsPlayerStates *state = data.get_state<SceNgsPlayerStates>();
    PlayerLogicalState *logical = data.get_logical_state<PlayerLogicalState>();
    SceNgsPlayerParams *params = data.get_parameters<SceNgsPlayerParams>(mem);

    if (data.parent->state == VOICE_STATE_ACTIVE && previous == VOICE_STATE_AVAILABLE) {
        state->samples_generated_since_key_on = 0;
        state->bytes_consumed_since_key_on = 0;
        state->current_buffer = params->start_buffer;
        state->current_byte_position_in_buffer = params->start_bytes;
        logical->current_loop_count = 0;
        logical->decoded_pcm.clear();
        logical->decoded_pcm16.clear();
        logical->pcm16_phase = 0.0;
        logical->rate_resampler.reset();
        logical->adpcm_buffer.clear();
        logical->requested_initial_buffer = false;

        std::memset(&logical->adpcm_history, 0, sizeof(logical->adpcm_history));
    } else if (data.parent->is_keyed_off) {
        state->current_buffer = params->start_buffer;
        state->current_byte_position_in_buffer = params->start_bytes;
        logical->current_loop_count = 0;
        logical->pcm16_phase = 0.0;
        logical->rate_resampler.reset();
    }
}

bool PlayerModule::can_offload_hw(const MemState &mem, ModuleData &data, double &out_step) {
    const SceNgsPlayerParams *params = data.get_parameters<SceNgsPlayerParams>(mem);
    if (!params)
        return false;
    const int32_t sys_rate = data.parent->rack->system->sample_rate;
    if (sys_rate <= 0)
        return false;
    const int ch = params->channels == 0 ? 2 : params->channels;
    if (ch != 1 && ch != 2)
        return false;
    double step = 1.0;
    if (params->playback_frequency >= 1.0f) {
        double src_rate = params->playback_frequency;
        if (params->playback_scalar != 1.0f)
            src_rate *= params->playback_scalar;
        if (!std::isfinite(src_rate) || src_rate <= 0.0)
            return false;
        step = src_rate / static_cast<double>(sys_rate);
    }
    if (!std::isfinite(step) || step < 0.0625 || step > 16.0)
        return false;
    out_step = static_cast<double>(static_cast<float>(step));
    return true;
}

void PlayerModule::on_param_change(const MemState &mem, ModuleData &data) {
    const SceNgsPlayerParams *old_params = reinterpret_cast<SceNgsPlayerParams *>(data.last_info.data());
    SceNgsPlayerParams *new_params = static_cast<SceNgsPlayerParams *>(data.info.data.get(mem));

    // check for invalid playback values
    const auto is_invalid_playback_value = [](const float playback_value, const float max_value) {
        return std::isnan(playback_value) || (playback_value < 0.f) || (playback_value > max_value);
    };

    if (is_invalid_playback_value(new_params->playback_scalar, 10.f)) {
        new_params->playback_scalar = old_params->playback_scalar;
        LOG_ERROR_ONCE("Invalid playback rate scaling.");
        if (is_invalid_playback_value(new_params->playback_scalar, 10.f)) {
            new_params->playback_scalar = 1.0;
        }
    }

    if (is_invalid_playback_value(new_params->playback_frequency, 192000.f)) {
        new_params->playback_frequency = old_params->playback_frequency;
        LOG_ERROR_ONCE("Invalid playback frequency.");
        if (is_invalid_playback_value(new_params->playback_frequency, 192000.f)) {
            new_params->playback_frequency = 48000.f;
        }
    }

    if (old_params->playback_frequency != new_params->playback_frequency || old_params->playback_scalar != new_params->playback_scalar) {
        // Diagnostic (music playing far too slowly in a rhythm game): the rate a player voice is
        // told to play at, against the system's own, for the first changes of a session.
        static std::atomic<int> logged{ 0 };
        if (logged.fetch_add(1, std::memory_order_relaxed) < 40) {
            const ngs::System *system = data.parent && data.parent->rack ? data.parent->rack->system : nullptr;
            LOG_INFO("NGS player: plays at {} Hz x{} (was {} Hz x{}), the system at {} Hz in blocks of {} samples",
                new_params->playback_frequency, new_params->playback_scalar, old_params->playback_frequency, old_params->playback_scalar,
                system ? system->sample_rate : 0, system ? system->granularity : 0);
        }
    }
}

void PlayerModule::set_default_preset(const MemState &mem, ModuleData &data) {
    SceNgsPlayerStates *state = data.get_state<SceNgsPlayerStates>();
    PlayerLogicalState *logical = data.get_logical_state<PlayerLogicalState>();

    LOG_WARN_ONCE("Player reset state");
    *state = {};
    *logical = {};
}

bool PlayerModule::process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) {
    SceNgsPlayerParams *params = data.get_parameters<SceNgsPlayerParams>(mem);
    SceNgsPlayerStates *state = data.get_state<SceNgsPlayerStates>();
    PlayerLogicalState *logical = data.get_logical_state<PlayerLogicalState>();
    PlayerRuntimeState *runtime = data.get_runtime_state<PlayerRuntimeState>();
    bool finished = false;
    bool callback_aborted = false;
    bool waiting = false;
    const SceInt32 consumed_before = state->bytes_consumed_since_key_on;

    const int32_t sample_rate = data.parent->rack->system->sample_rate;
    const int32_t granularity = data.parent->rack->system->granularity;
    VoiceHwState &hw = data.hw_state();
    const bool pcm16_mode = hw.tick_use_hw;

    // fix right now because it might be set by default in SceNgsVoiceInit, which we do not support
    if (params->channels == 0) {
        params->channels = 2;
    }

    // If decoder hasn't been initialized
    if (!runtime->decoder) {
        // Create decoder specifying the desired destination sample rate
        runtime->decoder = std::make_unique<PCMDecoderState>(static_cast<float>(sample_rate));
    }

    if (pcm16_mode) {
        logical->decoded_pcm16.compact();
        if (!logical->decoded_pcm.empty()) {
            const uint32_t target_ch = (params->channels == 1) ? 1u : 2u;
            migrate_pcm_to_pcm16(logical->decoded_pcm, logical->decoded_pcm16, target_ch, hw.tick_step);
            logical->rate_resampler.reset();
        }
    } else {
        logical->decoded_pcm.compact();
        if (!logical->decoded_pcm16.empty()) {
            const uint32_t leftover = logical->decoded_pcm16.available_frames();
            const uint32_t ch = logical->decoded_pcm16.channels;
            const int16_t *src = logical->decoded_pcm16.read_ptr();
            std::vector<float> tmp(static_cast<size_t>(leftover) * 2);
            constexpr float inv_s16 = 1.0f / 32768.0f;
            if (ch == 1) {
                for (uint32_t i = 0; i < leftover; i++) {
                    const float s = src[i] * inv_s16;
                    tmp[i * 2 + 0] = s;
                    tmp[i * 2 + 1] = s;
                }
            } else {
                for (uint32_t i = 0; i < leftover * 2; i++)
                    tmp[i] = src[i] * inv_s16;
            }
            const uint8_t *tmp_bytes = reinterpret_cast<const uint8_t *>(tmp.data());
            float src_sample_rate = params->playback_frequency;
            if ((src_sample_rate >= 1.f) && (logical->rate_resampler.active || (params->playback_scalar != 1.f) || (static_cast<int>(src_sample_rate) != sample_rate))) {
                if (params->playback_scalar != 1.0f)
                    src_sample_rate *= params->playback_scalar;
                logical->rate_resampler.process(tmp_bytes, leftover, src_sample_rate, sample_rate, logical->decoded_pcm);
            } else {
                logical->decoded_pcm.append_bytes(tmp_bytes, leftover);
                logical->rate_resampler.pass_through(tmp_bytes, leftover);
            }
            logical->decoded_pcm16.clear();
            logical->pcm16_phase = 0.0;
        }
    }

    const double step = hw.tick_step;
    double prev_phase = 0.0;
    double exact_src = 0.0;
    uint32_t target_frames = static_cast<uint32_t>(granularity);
    if (pcm16_mode) {
        prev_phase = logical->pcm16_phase;
        exact_src = prev_phase + static_cast<double>(granularity) * step;
        target_frames = static_cast<uint32_t>(std::floor(exact_src));
    }

    // The guest may publish its initial buffer after parameters are snapshotted.
    const auto prefer_live_params_before_first_consume = [&]() {
        if (!(data.flags & ModuleData::PARAMS_LOCK) || state->bytes_consumed_since_key_on != 0)
            return;
        SceNgsPlayerParams *live = data.info.data.cast<SceNgsPlayerParams>().get(mem);
        if (!live)
            return;
        const int buf = state->current_buffer;
        if (buf < 0 || buf >= SCE_NGS_PLAYER_MAX_BUFFERS)
            return;
        if ((!params->buffer_params[buf].buffer || params->buffer_params[buf].bytes_count <= 0)
            && live->buffer_params[buf].buffer && live->buffer_params[buf].bytes_count > 0)
            params = live;
    };

    // Some guests wait for a callback before supplying the first buffer.
    const auto request_initial_buffer = [&]() {
        if (state->bytes_consumed_since_key_on != 0 || logical->requested_initial_buffer)
            return false;
        logical->requested_initial_buffer = true;

        const int buf = state->current_buffer;
        const uint32_t buf_addr = (buf >= 0 && buf < SCE_NGS_PLAYER_MAX_BUFFERS)
            ? params->buffer_params[buf].buffer.address()
            : 0;
        if (!data.callback || !buf_addr)
            return false;

        if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_PLAYER_SWAPPED_BUFFER, buf, buf_addr, scheduler_lock, voice_lock)) {
            callback_aborted = true;
            return false;
        }
        params = data.get_parameters<SceNgsPlayerParams>(mem);
        prefer_live_params_before_first_consume();
        return true;
    };

    prefer_live_params_before_first_consume();

    auto available_frames = [&]() -> uint32_t {
        return pcm16_mode ? logical->decoded_pcm16.available_frames() : logical->decoded_pcm.available_frames();
    };

    while (available_frames() < target_frames) {
        if (state->current_buffer < 0 || state->current_buffer >= SCE_NGS_PLAYER_MAX_BUFFERS) {
            finished = true;
            break;
        }
        if (!params->buffer_params[state->current_buffer].buffer && state->bytes_consumed_since_key_on != 0) {
            if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_PLAYER_END_OF_DATA, 0, 0, scheduler_lock, voice_lock))
                return false;
            finished = true;
            break;
        }
        if (!params->buffer_params[state->current_buffer].buffer
            || (params->buffer_params[state->current_buffer].bytes_count == 0)) {
            if (state->current_buffer > -1) {
                const int next_buffer_index = params->buffer_params[state->current_buffer].next_buffer_index;
                if (next_buffer_index > -1
                    && next_buffer_index < SCE_NGS_PLAYER_MAX_BUFFERS
                    && params->buffer_params[next_buffer_index].buffer
                    && params->buffer_params[next_buffer_index].bytes_count > 0) {
                    state->current_buffer = next_buffer_index;
                    state->current_byte_position_in_buffer = 0;
                    logical->current_loop_count = 0;
                    continue;
                }
            }

        }
        if ((!params->buffer_params[state->current_buffer].buffer
                || params->buffer_params[state->current_buffer].bytes_count <= 0)
            && !has_playable_buffer(*params, state->current_buffer)) {
            if (state->bytes_consumed_since_key_on == 0) {
                if (request_initial_buffer())
                    continue;
                if (callback_aborted)
                    return false;
            } else if (chain_ends_empty(*params, state->current_buffer)) {
                if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_PLAYER_END_OF_DATA, 0, 0, scheduler_lock, voice_lock))
                    return false;
                finished = true;
                break;
            }
            // A valid chain entry can be published by the guest after this update.
            waiting = true;
            break;
        } else if (state->current_byte_position_in_buffer >= params->buffer_params[state->current_buffer].bytes_count) {
            const int32_t prev_index = state->current_buffer;
            state->current_byte_position_in_buffer = 0;
            logical->current_loop_count++;

            // Enable looping over the buffer if needed
            if (params->buffer_params[state->current_buffer].loop_count != -1
                && logical->current_loop_count > params->buffer_params[state->current_buffer].loop_count) {
                state->current_buffer = params->buffer_params[state->current_buffer].next_buffer_index;
                logical->current_loop_count = 0;

                if (state->current_buffer < 0 || state->current_buffer >= SCE_NGS_PLAYER_MAX_BUFFERS) {
                    if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_PLAYER_END_OF_DATA, 0, 0, scheduler_lock, voice_lock))
                        return false;
                    params = data.get_parameters<SceNgsPlayerParams>(mem);

                    // we are done
                    finished = true;
                    break;
                } else {
                    if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_PLAYER_SWAPPED_BUFFER, prev_index,
                            params->buffer_params[state->current_buffer].buffer.address(), scheduler_lock, voice_lock))
                        return false;
                }
            } else {
                if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_PLAYER_LOOPED_BUFFER, logical->current_loop_count,
                        params->buffer_params[state->current_buffer].buffer.address(), scheduler_lock, voice_lock))
                    return false;
            }

            params = data.get_parameters<SceNgsPlayerParams>(mem);
            continue;
        }

        if (params->channels == 0)
            params->channels = 2;
        if (params->channels < 0 || params->channels > SCE_NGS_PLAYER_MAX_PCM_CHANNELS
            || state->current_byte_position_in_buffer < 0)
            return true;

        runtime->decoder->source_channels = params->channels;
        runtime->decoder->source_frequency = params->playback_frequency;
        // Enable ADPCM mode on the decoder if needed, and restore state
        runtime->decoder->he_adpcm = static_cast<bool>(params->type);
        if (runtime->decoder->he_adpcm) {
            std::copy_n(logical->adpcm_history, runtime->decoder->source_channels, runtime->decoder->adpcm_history);
        }

        auto *input = params->buffer_params[state->current_buffer].buffer.cast<uint8_t>().get(mem);

        DecoderSize samples_count;
        uint32_t samples_needed;
        if (pcm16_mode) {
            samples_needed = target_frames - logical->decoded_pcm16.available_frames();
        } else {
            // we need to know how many samples (not bytes!) we need to send (just enough for the system granularity)
            samples_needed = granularity - logical->decoded_pcm.available_frames();

            if (params->playback_scalar != 1.0f) {
                samples_needed = static_cast<uint32_t>(samples_needed * params->playback_scalar) + 0x10;
            }
            if (static_cast<int>(params->playback_frequency) != sample_rate) {
                samples_needed = static_cast<uint32_t>((samples_needed * params->playback_frequency) / sample_rate) + 0x10;
            }
        }

        // Convert samples count to actual bytes count that we need
        uint32_t bytes_to_send;
        if (runtime->decoder->he_adpcm) {
            bytes_to_send = (samples_needed + 27) / 28 * params->channels * 16;
        } else {
            bytes_to_send = samples_needed * params->channels * sizeof(int16_t);
        }

        // makes the value 4 bits aligned so we have no issue with decoding, adpcm or not and whether the sound is mono or stereo
        bytes_to_send = std::min<uint32_t>(bytes_to_send, params->buffer_params[state->current_buffer].bytes_count - state->current_byte_position_in_buffer);

        const uint8_t *chunk = input + state->current_byte_position_in_buffer;
        bool decoded_new_audio = true;
        uint32_t consumed_bytes = bytes_to_send;

        if (runtime->decoder->he_adpcm) {
            const uint32_t carried_bytes = static_cast<uint32_t>(logical->adpcm_buffer.size());
            const auto init_bytes_to_send = bytes_to_send;
            const uint32_t frame_size = 0x10 * params->channels;
            // We may have a partial HE-ADPCM frame carried over from the previous chunk,
            // so combine staged bytes with the current input before deciding how much is decodable.
            const auto combined_bytes = carried_bytes + bytes_to_send;
            const uint32_t full_frames = combined_bytes / frame_size;
            const uint32_t bytes_to_send_adpcm = full_frames * frame_size;
            const uint32_t chunk_bytes_needed = (bytes_to_send_adpcm > carried_bytes) ? (bytes_to_send_adpcm - carried_bytes) : 0;

            // HE-ADPCM requires full frames (0x10 bytes per channel).
            // We accumulate leftover bytes from previous chunks until we have enough to form one or more complete frames, then send them in a single block.
            decoded_new_audio = (bytes_to_send_adpcm != 0);
            const uint8_t *adpcm_src = nullptr;
            if (carried_bytes == 0) {
                adpcm_src = chunk;
            } else {
                // Case 2: We have leftover -> complete the partial frame first
                const size_t old_size = logical->adpcm_buffer.size();
                logical->adpcm_buffer.resize(old_size + init_bytes_to_send);
                std::memcpy(logical->adpcm_buffer.data() + old_size, chunk, init_bytes_to_send);
                adpcm_src = logical->adpcm_buffer.data();
            }

            if (decoded_new_audio) {
                if (pcm16_mode) {
                    logical->decoded_pcm16.set_channels(static_cast<uint32_t>(params->channels));
                    const uint32_t out_frames = full_frames * 28;
                    int16_t *dst = logical->decoded_pcm16.append_uninitialized(out_frames);
                    runtime->decoder->decode_he_adpcm(adpcm_src, bytes_to_send_adpcm, dst);
                } else {
                    runtime->decoder->send(adpcm_src, bytes_to_send_adpcm);
                }
            }

            // Compute leftover bytes that do not form a complete frame (typically end-of-buffer)
            const uint32_t leftover_bytes = combined_bytes - bytes_to_send_adpcm;
            logical->adpcm_buffer.resize(combined_bytes);
            if (leftover_bytes > 0) {
                if (carried_bytes == 0) {
                    std::memcpy(logical->adpcm_buffer.data(), chunk + chunk_bytes_needed, leftover_bytes);
                } else if (bytes_to_send_adpcm > 0) {
                    // Keep only the undecoded tail so the next iteration can complete the frame
                    std::memmove(logical->adpcm_buffer.data(), logical->adpcm_buffer.data() + bytes_to_send_adpcm, leftover_bytes);
                }
            }
            logical->adpcm_buffer.resize(leftover_bytes);

            consumed_bytes = init_bytes_to_send;
        } else if (pcm16_mode) {
            const uint32_t frame_bytes = static_cast<uint32_t>(params->channels) * sizeof(int16_t);
            const uint32_t copy_frames = bytes_to_send / frame_bytes;
            decoded_new_audio = (copy_frames > 0);
            if (decoded_new_audio) {
                logical->decoded_pcm16.set_channels(static_cast<uint32_t>(params->channels));
                int16_t *dst = logical->decoded_pcm16.append_uninitialized(copy_frames);
                std::memcpy(dst, chunk, static_cast<size_t>(copy_frames) * frame_bytes);
            }
        } else {
            runtime->decoder->send(chunk, bytes_to_send);
        }

        state->current_byte_position_in_buffer += consumed_bytes;
        state->bytes_consumed_since_key_on += consumed_bytes;
        state->total_bytes_consumed += consumed_bytes;
        // save he_adpcm state
        if (runtime->decoder->he_adpcm && decoded_new_audio) {
            std::copy_n(runtime->decoder->adpcm_history, runtime->decoder->source_channels, logical->adpcm_history);
        }

        if (!decoded_new_audio || pcm16_mode) {
            continue;
        }

        runtime->decoder->receive(nullptr, &samples_count);

        // Playback rate scaling
        float src_sample_rate = params->playback_frequency;
        if ((src_sample_rate >= 1.f) && (logical->rate_resampler.active || (params->playback_scalar != 1.f) || (static_cast<int>(src_sample_rate) != sample_rate))) {
            runtime->decoded_chunk.resize(static_cast<size_t>(samples_count.samples) * sizeof(float) * 2);
            runtime->decoder->receive(runtime->decoded_chunk.data(), nullptr);

            if (params->playback_scalar != 1.0f) {
                src_sample_rate *= params->playback_scalar;
            }

            logical->rate_resampler.process(runtime->decoded_chunk.data(), samples_count.samples, src_sample_rate, sample_rate, logical->decoded_pcm);

        } else {
            uint8_t *decoded_dest = logical->decoded_pcm.append_uninitialized_bytes(samples_count.samples);
            runtime->decoder->receive(decoded_dest, nullptr);
            logical->rate_resampler.pass_through(decoded_dest, samples_count.samples);
        }
    }

    // A second on an empty buffer ends the voice (ModuleData::starved).
    if (data.starved(waiting && state->bytes_consumed_since_key_on == consumed_before && available_frames() == 0)) {
        const int32_t index = state->current_buffer;
        const bool valid = index >= 0 && index < SCE_NGS_PLAYER_MAX_BUFFERS;
        log_starved_end("player", index, valid ? params->buffer_params[index].buffer.address() : 0,
            valid ? params->buffer_params[index].bytes_count : 0, valid ? params->buffer_params[index].loop_count : 0,
            valid ? params->buffer_params[index].next_buffer_index : -1, state->bytes_consumed_since_key_on);
        if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_PLAYER_END_OF_DATA, 0, 0, scheduler_lock, voice_lock))
            return false;
        finished = true;
    }

    uint32_t samples_to_be_passed = 0;
    if (pcm16_mode) {
        const uint32_t avail = logical->decoded_pcm16.available_frames();
        const uint32_t take = std::min<uint32_t>(avail, target_frames);
        const uint32_t ch = logical->decoded_pcm16.channels;
        if (take > 0) {
            hw.tick_pcm16.resize(static_cast<size_t>(take) * ch);
            std::memcpy(hw.tick_pcm16.data(), logical->decoded_pcm16.read_ptr(), static_cast<size_t>(take) * ch * sizeof(int16_t));
            logical->decoded_pcm16.consume_frames(take);
            hw.tick_produced_pcm16 = true;
            hw.tick_pcm16_frames = take;
            hw.tick_pcm16_channels = static_cast<int>(ch);
        }
        if (take == target_frames) {
            logical->pcm16_phase = exact_src - static_cast<double>(target_frames);
            samples_to_be_passed = static_cast<uint32_t>(granularity);
        } else {
            logical->pcm16_phase = 0.0;
            if (take > 0)
                samples_to_be_passed = std::clamp<uint32_t>(static_cast<uint32_t>(std::round((static_cast<double>(take) - prev_phase) / step)), 1u, static_cast<uint32_t>(granularity));
        }
    } else {
        const uint32_t available_samples = logical->decoded_pcm.available_frames();
        samples_to_be_passed = std::min<uint32_t>(available_samples, granularity);

        if (available_samples >= static_cast<uint32_t>(granularity)) {
            data.parent->products[0].data = logical->decoded_pcm.read_bytes();
        } else {
            data.ensure_scratch_size(static_cast<size_t>(granularity) * sizeof(float) * 2);
            std::ranges::fill(data.scratch_data, 0);
            if (available_samples > 0) {
                std::memcpy(data.scratch_data.data(), logical->decoded_pcm.read_bytes(), static_cast<size_t>(available_samples) * sizeof(float) * 2);
            }
            data.parent->products[0].data = data.scratch_data.data();
        }

        logical->decoded_pcm.consume_frames(samples_to_be_passed);
    }
    state->samples_generated_since_key_on += samples_to_be_passed * params->channels;
    state->samples_generated_total += samples_to_be_passed * params->channels;

    return finished;
}

void PlayerModule::cleanup_voice_state(ModuleData &data) {
    data.runtime_state.reset();
}

} // namespace ngs
