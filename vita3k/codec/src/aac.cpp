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

#include <codec/state.h>

#define DEBUG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>

#if defined(__SWITCH__) && !defined(VITA3K_SWITCH32)
// The devkitPro portlib ships libavcodec's public headers but not this internal
// one, which defines FFCodec and ffcodec(). Without it the AAC decoder has to be
// driven through avcodec_send_packet/avcodec_receive_frame, which cannot report
// how many bytes of the elementary stream a frame consumed - sceAudiodec hands
// over a 1536-byte window holding several frames and needs exactly that number.
// external/ffmpeg carries the matching headers: its avcodec.h, codec.h,
// codec_id.h, packet.h and defs.h are byte-identical to the portlib's (both
// libavcodec 61.19), so this describes the same FFCodec layout the portlib's
// libavcodec.a was compiled with.
#include "../../../external/ffmpeg/include/libavcodec/codec_internal.h"
#else
// The 32-bit build's FFmpeg (deps32, also libavcodec 61.19) installs it.
#include <libavcodec/codec_internal.h>
#endif
}

#include <util/log.h>

#include <algorithm>

AacDecoderState::AacDecoderState(uint32_t sample_rate, uint32_t channels, bool sbr) {
    // SBR doubles the core rate the game gives
    output_sample_rate = sbr ? sample_rate * 2 : sample_rate;
    output_channels = channels;
    is_sbr = sbr;

    codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    assert(codec);

    context = avcodec_alloc_context3(codec);
    assert(context);

    frame = av_frame_alloc();

    context->codec_type = AVMEDIA_TYPE_AUDIO;
    av_channel_layout_default(&context->ch_layout, channels);
    context->sample_rate = sample_rate;

    int err = avcodec_open2(context, codec, nullptr);
    assert(err == 0);
    // The converter is made at the first frame, from what it holds (receive).
}

AacDecoderState::~AacDecoderState() {
    av_frame_free(&frame);
    swr_free(&swr);
}

uint32_t AacDecoderState::get(DecoderQuery query) {
    switch (query) {
    case DecoderQuery::CHANNELS: return output_channels;
    case DecoderQuery::BIT_RATE: return context->bit_rate;
    case DecoderQuery::SAMPLE_RATE: return output_sample_rate;
    default:
        return 0;
    }
}

bool AacDecoderState::send(const uint8_t *data, uint32_t size) {
    AVPacket *packet = av_packet_alloc();
    packet->data = const_cast<uint8_t *>(data);
    packet->size = size;

    av_frame_unref(frame);

    const FFCodec *ff_codec = ffcodec(codec);
    int got_frame;
    int len = ff_codec->cb.decode(context, frame, &got_frame, packet);
    assert(got_frame);

    av_packet_free(&packet);
    if (len < 0) {
        LOG_WARN("Error sending Aac packet: {}.", codec_error_name(len));
        return false;
    }

    es_size_used = static_cast<uint32_t>(len);

    return true;
}

bool AacDecoderState::receive(uint8_t *data, DecoderSize *size) {
    if (frame->nb_samples <= 0) {
        if (size)
            size->samples = 0;
        return true;
    }

    const int input_sample_rate = frame->sample_rate > 0 ? frame->sample_rate : context->sample_rate;
    const int input_channels = frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels : context->ch_layout.nb_channels;
    if (input_sample_rate <= 0 || input_channels <= 0) {
        LOG_WARN("AAC frame has an invalid format: {} Hz, {} channels.", input_sample_rate, input_channels);
        return false;
    }

    if (!swr || configured_input_sample_rate != input_sample_rate || configured_input_channels != input_channels
        || configured_input_format != frame->format) {
        AVChannelLayout input_layout{};
        if (frame->ch_layout.nb_channels > 0)
            av_channel_layout_copy(&input_layout, &frame->ch_layout);
        else
            av_channel_layout_default(&input_layout, input_channels);
        AVChannelLayout output_layout{};
        av_channel_layout_default(&output_layout, static_cast<int>(output_channels));

        SwrContext *new_swr = nullptr;
        const int ret = swr_alloc_set_opts2(&new_swr,
            &output_layout, AV_SAMPLE_FMT_S16, static_cast<int>(output_sample_rate),
            &input_layout, static_cast<AVSampleFormat>(frame->format), input_sample_rate,
            0, nullptr);
        av_channel_layout_uninit(&output_layout);
        av_channel_layout_uninit(&input_layout);
        if (ret < 0 || !new_swr || swr_init(new_swr) < 0) {
            swr_free(&new_swr);
            LOG_WARN("Failed to configure the AAC converter: {} Hz {} ch -> {} Hz {} ch.", input_sample_rate, input_channels, output_sample_rate, output_channels);
            return false;
        }

        swr_free(&swr);
        swr = new_swr;
        configured_input_sample_rate = input_sample_rate;
        configured_input_channels = input_channels;
        configured_input_format = frame->format;
    }

    // The game's buffer holds one frame: 1024 samples, 2048 with SBR.
    const int max_samples = is_sbr ? 2048 : 1024;
    int converted_samples;
    if (data) {
        const int capacity = std::min(swr_get_out_samples(swr, frame->nb_samples), max_samples);
        converted_samples = swr_convert(swr, &data, capacity, const_cast<const uint8_t **>(frame->extended_data), frame->nb_samples);
        if (converted_samples < 0) {
            LOG_WARN("AAC conversion failed: {}.", codec_error_name(converted_samples));
            return false;
        }
    } else {
        converted_samples = std::min(swr_get_out_samples(swr, frame->nb_samples), max_samples);
    }

    if (size) {
        size->samples = static_cast<uint32_t>(converted_samples);
    }

    return true;
}

uint32_t AacDecoderState::get_es_size() {
    return es_size_used;
}

void AacDecoderState::flush() {
    DecoderState::flush();

    // The converter still holds samples of the previous stream.
    const std::lock_guard<std::mutex> lock(codec_mutex);
    swr_free(&swr);
    av_frame_unref(frame);
}
