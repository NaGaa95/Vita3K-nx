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
#include <util/log.h>

extern "C" {
#include <libswresample/swresample.h>
}

#include <cassert>
#include <cmath>
#include <cstring>

namespace ngs {

SwrContext *Atrac9Module::swr_mono_to_stereo = nullptr;
SwrContext *Atrac9Module::swr_stereo = nullptr;

// After this many failures in a row, the data is damaged and not just badly cut.
static constexpr uint32_t MIN_DAMAGED_SUPERFRAMES = 4;

// Returns the first buffer with data in the chain that starts after an empty one, or -1.
static int32_t next_buffer_with_data(const SceNgsAT9Params &params, int32_t index) {
    for (int visited = 0; visited < SCE_NGS_AT9_MAX_BUFFER_PARAMS; visited++) {
        index = params.buffer_params[index].next_buffer_index;
        if (index < 0 || index >= SCE_NGS_AT9_MAX_BUFFER_PARAMS)
            break;
        if (params.buffer_params[index].buffer && params.buffer_params[index].bytes_count > 0)
            return index;
    }
    return -1;
}

std::unique_ptr<ModuleLogicalState> Atrac9Module::create_logical_state() const {
    return std::make_unique<Atrac9LogicalState>();
}

std::unique_ptr<ModuleRuntimeState> Atrac9Module::create_runtime_state() const {
    return std::make_unique<Atrac9RuntimeState>();
}

void Atrac9Module::on_state_change(const MemState &mem, ModuleData &data, const VoiceState previous) {
    SceNgsAT9States *state = data.get_state<SceNgsAT9States>();
    Atrac9LogicalState *logical = data.get_logical_state<Atrac9LogicalState>();

    if (data.parent->state == VOICE_STATE_ACTIVE && previous == VOICE_STATE_AVAILABLE) {
        state->samples_generated_since_key_on = 0;
        state->bytes_consumed_since_key_on = 0;
        state->current_byte_position_in_buffer = 0;
        logical->current_loop_count = 0;
        state->current_buffer = 0;
        logical->decoded_pcm.clear();
        logical->decoded_pcm16.clear();
        logical->pcm16_phase = 0.0;
        logical->rate_resampler.reset();
        logical->superframe_staging.clear();
        logical->failed_superframes = 0;
        std::memset(&logical->saved_state, 0, sizeof(logical->saved_state));
    } else if (data.parent->is_keyed_off) {
        state->current_byte_position_in_buffer = 0;
        logical->current_loop_count = 0;
        state->current_buffer = 0;
        logical->pcm16_phase = 0.0;
        logical->rate_resampler.reset();
    }
}

bool Atrac9Module::can_offload_hw(const MemState &mem, ModuleData &data, double &out_step) {
    const SceNgsAT9Params *params = data.get_parameters<SceNgsAT9Params>(mem);
    if (!params)
        return false;
    const int32_t sys_rate = data.parent->rack->system->sample_rate;
    if (sys_rate <= 0)
        return false;
    double src_rate = params->playback_frequency;
    if (params->playback_scalar != 1.0f)
        src_rate *= params->playback_scalar;
    if (!std::isfinite(src_rate) || src_rate <= 0.0)
        return false;
    const double step = src_rate / static_cast<double>(sys_rate);
    if (!std::isfinite(step) || step < 0.0625 || step > 16.0)
        return false;
    out_step = static_cast<double>(static_cast<float>(step));
    return true;
}

bool Atrac9Module::decode_more_data(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, const SceNgsAT9Params *params, SceNgsAT9States *state, Atrac9LogicalState *logical, Atrac9RuntimeState *runtime, const bool pcm16_mode, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) {
    const SceNgsAT9BufferParams &bufparam = params->buffer_params[state->current_buffer];

    const bool config_changed = (params->config_data != logical->decoder_config);

    // re-create the decoder if necessary
    if (!runtime->decoder || config_changed) {
        runtime->decoder = std::make_unique<Atrac9DecoderState>(params->config_data);
        if (config_changed) {
            logical->decoder_config = params->config_data;
            std::memset(&logical->saved_state, 0, sizeof(logical->saved_state));
            logical->superframe_staging.clear();
        }
    }

    // re-apply the logical decoder state before we resume decoding
    runtime->decoder->load_state(&logical->saved_state);

    if (state->current_byte_position_in_buffer >= bufparam.bytes_count) {
        const int32_t prev_index = state->current_buffer;

        // A swap or a loop restarts the stream on a superframe boundary, so the
        // decoder's frame index has to restart with it. Left stale, the first frame
        // of the new buffer declares itself first-in-superframe while the decoder
        // still believes it is mid-superframe, and LibAtrac9 rejects that and every
        // frame after it - the stream goes silent for good. The saved state is left
        // alone on purpose: the reload at the top of the next call restores the MDCT
        // overlap, so a loop stays seamless. A superframe that genuinely straddles
        // the two buffers is still mid-superframe and must not be reset.
        if (logical->superframe_staging.empty())
            runtime->decoder->flush();

        logical->current_loop_count++;
        state->current_byte_position_in_buffer = 0;

        if ((bufparam.loop_count != -1) && (logical->current_loop_count > bufparam.loop_count)) {
            state->current_buffer = bufparam.next_buffer_index;
            logical->current_loop_count = 0;

            if (state->current_buffer < 0 || state->current_buffer >= SCE_NGS_AT9_MAX_BUFFER_PARAMS) {
                data.invoke_callback(kern, mem, thread_id, SCE_NGS_AT9_END_OF_DATA, 0, 0, scheduler_lock, voice_lock);

                // we are done
                return false;
            } else {
                data.invoke_callback(kern, mem, thread_id, SCE_NGS_AT9_SWAPPED_BUFFER, prev_index,
                    params->buffer_params[state->current_buffer].buffer.address(), scheduler_lock, voice_lock);
            }
        } else {
            // A superframe cut by the end of the buffer does not continue at its start.
            if (!logical->superframe_staging.empty()) {
                logical->superframe_staging.clear();
                runtime->decoder->flush();
                std::memset(&logical->saved_state, 0, sizeof(logical->saved_state));
            }
            data.invoke_callback(kern, mem, thread_id, SCE_NGS_AT9_LOOPED_BUFFER, logical->current_loop_count,
                params->buffer_params[state->current_buffer].buffer.address(), scheduler_lock, voice_lock);
        }

        // re-call this function
        return true;
    }

    // now we are sure we have a buffer with some data in it
    uint8_t *input = bufparam.buffer.cast<uint8_t>().get(mem) + state->current_byte_position_in_buffer;

    const uint32_t superframe_size = runtime->decoder->get(DecoderQuery::AT9_SUPERFRAME_SIZE);
    if (superframe_size == 0)
        return false;
    uint32_t frame_bytes_gotten = bufparam.bytes_count - state->current_byte_position_in_buffer;
    if (frame_bytes_gotten < superframe_size || !logical->superframe_staging.empty()) {
        // the superframe overlaps two buffers...
        uint32_t bytes_transferred = std::min<uint32_t>(frame_bytes_gotten, superframe_size - static_cast<uint32_t>(logical->superframe_staging.size()));
        uint32_t old_size = static_cast<uint32_t>(logical->superframe_staging.size());
        logical->superframe_staging.resize(old_size + bytes_transferred);
        std::memcpy(logical->superframe_staging.data() + old_size, input, bytes_transferred);

        if (logical->superframe_staging.size() < superframe_size) {
            // continue getting data
            state->current_byte_position_in_buffer = bufparam.bytes_count;
            return true;
        }

        // make the byte position negative, will be positive at the end
        state->current_byte_position_in_buffer = -static_cast<int32_t>(old_size);
        input = logical->superframe_staging.data();
    }

    const uint32_t samples_per_frame = runtime->decoder->get(DecoderQuery::AT9_SAMPLE_PER_FRAME);
    const uint32_t samples_per_superframe = runtime->decoder->get(DecoderQuery::AT9_SAMPLE_PER_SUPERFRAME);
    // we need to account for sampled skipped at the beginning or the end of the buffer
    uint32_t decoded_size = samples_per_superframe;
    uint32_t decoded_start_offset = 0;

    // some games (like Muramasa) send the atrac9 files with the header, we need to skip it
    if (std::memcmp(input, "RIFF", 4) == 0
        && std::memcmp(input + 8, "WAVE", 4) == 0) {
        // file header is 12 bytes long
        input += 3 * sizeof(uint32_t);
        state->current_byte_position_in_buffer += 3 * sizeof(uint32_t);

        while (std::memcmp(input, "data", 4) != 0) {
            // each chunk has a 4-byte identifier followed by its size (minus 8) in an int32
            const int32_t header_data = 2 * sizeof(uint32_t) + *reinterpret_cast<int32_t *>(input + 4);
            state->current_byte_position_in_buffer += header_data;
            input += header_data;
        }

        state->current_byte_position_in_buffer += 2 * sizeof(uint32_t);
        return true;
    }

    // if the superframe is across two buffers, I don't know how to interpret the skipped samples (which are in the middle of the frame)...
    if (logical->superframe_staging.empty()) {
        // remove skipped samples at the beginning and the end of the buffer
        // in case you have more than a superframe of samples skipped (I don't know if this can happen)
        const uint32_t sample_index = (state->current_byte_position_in_buffer / superframe_size) * samples_per_superframe;
        if (bufparam.samples_discard_start_off > sample_index) {
            // first chunk
            const uint32_t skipped_samples = std::min(samples_per_superframe, static_cast<uint32_t>(bufparam.samples_discard_start_off - sample_index));
            decoded_start_offset += skipped_samples;
            decoded_size -= skipped_samples;
        }

        const uint32_t samples_left_after = (frame_bytes_gotten / superframe_size - 1) * samples_per_superframe;
        if (bufparam.samples_discard_end_off > samples_left_after) {
            // last chunk
            decoded_size -= std::min(decoded_size, static_cast<uint32_t>(bufparam.samples_discard_end_off - samples_left_after));
        }
    }

    const uint32_t channel_count = runtime->decoder->get(DecoderQuery::CHANNELS);
    if (pcm16_mode)
        runtime->decoded_superframe_pcm16.resize(static_cast<size_t>(samples_per_superframe) * channel_count);
    else
        runtime->decoded_superframe_samples.resize(static_cast<size_t>(samples_per_superframe) * sizeof(float) * 2);
    bool got_decode_error = false;

    // decode a whole superframe at a time
    const int32_t superframe_start_position = state->current_byte_position_in_buffer;
    const uint8_t *const superframe_end = input + superframe_size;
    uint32_t decoded_superframe_pos = 0;
    for (uint32_t frame = 0; frame < runtime->decoder->get(DecoderQuery::AT9_FRAMES_IN_SUPERFRAME); frame++) {
        // don't let frames start past their superframe's end
        if (input >= superframe_end) {
            got_decode_error = true;
            break;
        }
        if (!runtime->decoder->send(input, static_cast<uint32_t>(superframe_end - input))) {
            got_decode_error = true;
            break;
        }

        if (pcm16_mode) {
            DecoderSize decoder_size;
            runtime->decoder->receive(
                reinterpret_cast<uint8_t *>(runtime->decoded_superframe_pcm16.data() + decoded_superframe_pos),
                &decoder_size);
            decoded_superframe_pos += decoder_size.samples * channel_count;
        } else {
            // convert from int16 to float
            runtime->temporary_bytes.resize(static_cast<size_t>(samples_per_frame) * sizeof(int16_t) * channel_count);
            DecoderSize decoder_size;
            runtime->decoder->receive(runtime->temporary_bytes.data(), &decoder_size);

            SwrContext *swr;
            if (channel_count == 1) {
                if (!swr_mono_to_stereo) {
                    AVChannelLayout layout_mono = AV_CHANNEL_LAYOUT_MONO;
                    AVChannelLayout layout_stereo = AV_CHANNEL_LAYOUT_STEREO;

                    int ret = swr_alloc_set_opts2(&swr_mono_to_stereo,
                        &layout_stereo, AV_SAMPLE_FMT_FLT, 480000,
                        &layout_mono, AV_SAMPLE_FMT_S16, 480000,
                        0, nullptr);
                    assert(ret == 0);
                    ret = swr_init(swr_mono_to_stereo);
                    assert(ret == 0);
                }

                swr = swr_mono_to_stereo;
            } else {
                if (!swr_stereo) {
                    AVChannelLayout layout_stereo = AV_CHANNEL_LAYOUT_STEREO;
                    int ret = swr_alloc_set_opts2(&swr_stereo,
                        &layout_stereo, AV_SAMPLE_FMT_FLT, 480000,
                        &layout_stereo, AV_SAMPLE_FMT_S16, 480000,
                        0, nullptr);
                    assert(ret == 0);
                    ret = swr_init(swr_stereo);
                    assert(ret == 0);
                }

                swr = swr_stereo;
            }

            const uint8_t *swr_data_in = runtime->temporary_bytes.data();
            uint8_t *swr_data_out = runtime->decoded_superframe_samples.data() + decoded_superframe_pos;
            swr_convert(swr, &swr_data_out, decoder_size.samples, &swr_data_in, decoder_size.samples);

            decoded_superframe_pos += decoder_size.samples * sizeof(float) * 2;
        }

        input += runtime->decoder->get_es_size();
        state->current_byte_position_in_buffer += runtime->decoder->get_es_size();
    }

    // In damaged data, what still decodes is noise: the start of a superframe that fails,
    // or a lone superframe after a run of failures.
    if (got_decode_error || logical->failed_superframes >= MIN_DAMAGED_SUPERFRAMES) {
        if (pcm16_mode)
            std::ranges::fill(runtime->decoded_superframe_pcm16, int16_t{ 0 });
        else
            std::ranges::fill(runtime->decoded_superframe_samples, 0);
    }
    logical->failed_superframes = got_decode_error ? logical->failed_superframes + 1 : 0;

    if (pcm16_mode) {
        logical->decoded_pcm16.set_channels(channel_count);
        logical->decoded_pcm16.append(
            runtime->decoded_superframe_pcm16.data() + static_cast<size_t>(decoded_start_offset) * channel_count,
            decoded_size);
    } else {
        const int32_t sample_rate = data.parent->rack->system->sample_rate;
        const uint8_t *const decoded_frames = runtime->decoded_superframe_samples.data() + decoded_start_offset * sizeof(float) * 2;
        if (logical->rate_resampler.active || params->playback_scalar != 1 || static_cast<int>(std::round(params->playback_frequency)) != sample_rate) {
            double src_sample_rate = params->playback_frequency;
            if (params->playback_scalar != 1.0f) {
                src_sample_rate *= params->playback_scalar;
            }

            // sssume skipped samples happen before playback-rate scaling
            decoded_size = logical->rate_resampler.process(decoded_frames, decoded_size, src_sample_rate, sample_rate, logical->decoded_pcm);
        } else {
            logical->decoded_pcm.append_bytes(decoded_frames, decoded_size);
            logical->rate_resampler.pass_through(decoded_frames, decoded_size);
        }
    }

    if (got_decode_error) {
        // A decoder flush must resume at a superframe boundary. Set before the callback, which may key off and reset it.
        state->current_byte_position_in_buffer = superframe_start_position + static_cast<int32_t>(superframe_size);
        if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_AT9_DECODE_ERROR, state->current_byte_position_in_buffer,
                params->buffer_params[state->current_buffer].buffer.address(), scheduler_lock, voice_lock))
            return true;

        params = data.get_parameters<SceNgsAT9Params>(mem);

        // flush or we'll get an error next time we want to decode
        runtime->decoder->flush();
    }

    logical->superframe_staging.clear();

    state->bytes_consumed_since_key_on += superframe_size;
    state->total_bytes_consumed += superframe_size;
    runtime->decoder->export_state(&logical->saved_state);

    return true;
}

bool Atrac9Module::process(KernelState &kern, const MemState &mem, const SceUID thread_id, ModuleData &data, std::unique_lock<std::recursive_mutex> &scheduler_lock, std::unique_lock<std::mutex> &voice_lock) {
    const SceNgsAT9Params *params = data.get_parameters<SceNgsAT9Params>(mem);
    SceNgsAT9States *state = data.get_state<SceNgsAT9States>();
    Atrac9LogicalState *logical = data.get_logical_state<Atrac9LogicalState>();
    Atrac9RuntimeState *runtime = data.get_runtime_state<Atrac9RuntimeState>();
    assert(state);
    const uint32_t generation = data.parent->state_generation;
    VoiceHwState &hw = data.hw_state();
    const bool pcm16_mode = hw.tick_use_hw;
    const int32_t sys_rate = data.parent->rack->system->sample_rate;
    const uint32_t granularity = static_cast<uint32_t>(data.parent->rack->system->granularity);

    if (pcm16_mode) {
        logical->decoded_pcm16.compact();
        if (!logical->decoded_pcm.empty()) {
            const uint32_t ch = runtime->decoder ? runtime->decoder->get(DecoderQuery::CHANNELS) : static_cast<uint32_t>(params->channels);
            const uint32_t target_ch = (ch == 1) ? 1u : 2u;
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
            if (logical->rate_resampler.active || params->playback_scalar != 1.0f || static_cast<int>(std::round(params->playback_frequency)) != sys_rate) {
                double src_sample_rate = params->playback_frequency;
                if (params->playback_scalar != 1.0f)
                    src_sample_rate *= params->playback_scalar;
                logical->rate_resampler.process(tmp_bytes, leftover, src_sample_rate, sys_rate, logical->decoded_pcm);
            } else {
                logical->decoded_pcm.append_bytes(tmp_bytes, leftover);
                logical->rate_resampler.pass_through(tmp_bytes, leftover);
            }
            logical->decoded_pcm16.clear();
            logical->pcm16_phase = 0.0;
        }
    }

    double step = hw.tick_step;
    double prev_phase = 0.0;
    double exact_src = 0.0;
    uint32_t target_frames = granularity;
    if (pcm16_mode) {
        prev_phase = logical->pcm16_phase;
        exact_src = prev_phase + static_cast<double>(granularity) * step;
        target_frames = static_cast<uint32_t>(std::floor(exact_src));
    }

    bool is_finished = false;
    bool waiting = false;
    const SceInt32 consumed_before = state->bytes_consumed_since_key_on;
    auto available_frames = [&]() -> uint32_t {
        return pcm16_mode ? logical->decoded_pcm16.available_frames() : logical->decoded_pcm.available_frames();
    };
    // call decode more data until we either have an error or reached end of data
    while (available_frames() < target_frames) {
        if (state->current_buffer < 0 || state->current_buffer >= SCE_NGS_AT9_MAX_BUFFER_PARAMS) {
            is_finished = true;
            break;
        }
        const SceNgsAT9BufferParams &current_bufparam = params->buffer_params[state->current_buffer];
        if (!current_bufparam.buffer && state->bytes_consumed_since_key_on != 0) {
            if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_AT9_END_OF_DATA, 0, 0, scheduler_lock, voice_lock))
                return false;
            is_finished = true;
            break;
        }
        if (!current_bufparam.buffer || current_bufparam.bytes_count <= 0) {
            const int32_t next_buffer = next_buffer_with_data(*params, state->current_buffer);
            // Wait for publication without wrapping an empty buffer or ending its chain.
            if (next_buffer == -1) {
                waiting = true;
                break;
            }
            state->current_buffer = next_buffer;
            state->current_byte_position_in_buffer = 0;
            logical->current_loop_count = 0;
            continue;
        }
        // Without a valid configuration no data is ever decoded.
        if ((params->config_data & 0xFF) != 0xFE) {
            break;
        }
        const bool more_data = decode_more_data(kern, mem, thread_id, data, params, state, logical, runtime, pcm16_mode, scheduler_lock, voice_lock);
        if (data.parent->state_generation != generation || data.parent->is_paused)
            return false;
        params = data.get_parameters<SceNgsAT9Params>(mem);
        if (!more_data) {
            is_finished = true;
            break;
        }
    }

    // A second on an empty buffer ends the voice (ModuleData::starved).
    if (data.starved(waiting && state->bytes_consumed_since_key_on == consumed_before && available_frames() == 0)) {
        const SceNgsAT9BufferParams &waited = params->buffer_params[state->current_buffer];
        log_starved_end("ATRAC9", state->current_buffer, waited.buffer.address(), waited.bytes_count, waited.loop_count,
            waited.next_buffer_index, state->bytes_consumed_since_key_on);
        if (!data.invoke_callback(kern, mem, thread_id, SCE_NGS_AT9_END_OF_DATA, 0, 0, scheduler_lock, voice_lock))
            return false;
        is_finished = true;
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
            samples_to_be_passed = granularity;
        } else {
            logical->pcm16_phase = 0.0;
            if (take > 0)
                samples_to_be_passed = std::clamp<uint32_t>(static_cast<uint32_t>(std::round((static_cast<double>(take) - prev_phase) / step)), 1u, granularity);
        }
    } else {
        const uint32_t available_samples = logical->decoded_pcm.available_frames();
        samples_to_be_passed = std::min<uint32_t>(available_samples, granularity);

        if (available_samples >= granularity) {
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
    // Samples count as generated when they play, not when a superframe is
    // decoded ahead of them (games time their subtitles by it).
    // From Vita3K-Plus (nckstwrt).
    state->samples_generated_since_key_on += samples_to_be_passed * SCE_NGS_MAX_SYSTEM_CHANNELS;
    state->samples_generated_total += samples_to_be_passed * SCE_NGS_MAX_SYSTEM_CHANNELS;

    return is_finished;
}

void Atrac9Module::free_swr_contexts() {
    if (swr_mono_to_stereo) {
        swr_free(&swr_mono_to_stereo);
        swr_mono_to_stereo = nullptr;
    }
    if (swr_stereo) {
        swr_free(&swr_stereo);
        swr_stereo = nullptr;
    }
}

void Atrac9Module::cleanup_voice_state(ModuleData &data) {
    data.runtime_state.reset();
}

} // namespace ngs
