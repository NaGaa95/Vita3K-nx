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

#include <util/log.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
}

#if defined(__SWITCH__) && !defined(__SWITCH2__)

// the image compositor (VIC) copies the pictures, to addresses and pitches that are multiples of this
constexpr int COPY_ALIGNMENT = 256;

void HardwareVideo::attach(AVCodecContext *context) {
    if (!device && av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_NVTEGRA, nullptr, nullptr, 0) < 0) {
        LOG_ERROR("The video decoder of the console could not be opened");
        return;
    }
    context->hw_device_ctx = av_buffer_ref(device);
    // the pictures that are read back while the decoder goes on
    context->extra_hw_frames = 2;
}

const AVFrame *HardwareVideo::read_back(const AVFrame *picture) {
    if (picture->format != AV_PIX_FMT_NVTEGRA)
        return picture;

    if (!copy && !(copy = av_frame_alloc()))
        return nullptr;
    if (!copy->buf[0] || copy->width != picture->width || copy->height != picture->height) {
        av_frame_unref(copy);
        const int pitch = FFALIGN(picture->width, COPY_ALIGNMENT);
        const size_t luma_size = static_cast<size_t>(pitch) * FFALIGN(picture->height, 2);
        copy->buf[0] = av_buffer_alloc(luma_size * 3 / 2 + COPY_ALIGNMENT);
        if (!copy->buf[0])
            return nullptr;
        copy->format = AV_PIX_FMT_NV12;
        copy->width = picture->width;
        copy->height = picture->height;
        copy->data[0] = reinterpret_cast<uint8_t *>(FFALIGN(reinterpret_cast<uintptr_t>(copy->buf[0]->data), COPY_ALIGNMENT));
        copy->data[1] = copy->data[0] + luma_size;
        copy->linesize[0] = pitch;
        copy->linesize[1] = pitch;
    }
    if (const int result = av_hwframe_transfer_data(copy, picture, 0); result < 0) {
        LOG_ERROR_ONCE("A picture of the video decoder could not be read: {}", codec_error_name(result));
        return nullptr;
    }
    return copy;
}

#else

void HardwareVideo::attach(AVCodecContext *) {
}

const AVFrame *HardwareVideo::read_back(const AVFrame *picture) {
    return picture;
}

#endif

HardwareVideo::~HardwareVideo() {
    av_frame_free(&copy);
    av_buffer_unref(&device);
}
