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

#ifdef __SWITCH2__
extern "C" {
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
}

#include <switch.h>
#include <switch2/video/decoder.h>

#include <algorithm>
#include <chrono>
#endif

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

#ifdef __SWITCH2__

using Clock = std::chrono::steady_clock;

constexpr u64 SUBMIT_TIMEOUT_NS = 2'000'000;
constexpr u64 PICTURE_TIMEOUT_NS = 5'000'000;
constexpr auto STUCK_TIMEOUT = std::chrono::seconds(3);
constexpr auto LAST_PICTURES_TIMEOUT = std::chrono::milliseconds(500);
constexpr int MAX_LOST_PICTURES = 10;
constexpr AVRational NANOSECONDS{ 1, 1'000'000'000 };

struct HardwareVideoStream::Session {
    VideoDecoder decoder{};
    bool created = false;
    VideoFrame shown{};

    // MP4 to Annex B
    AVBSFContext *filter{};
    AVRational time_base{};
    int width{};
    int height{};

    // The decoder must be told which sample is the last one, so one more is always read
    AVPacket *sample = av_packet_alloc();
    AVPacket *following = av_packet_alloc();
    bool started = false;
    bool all_sent = false;
    bool ended = false;
    int lost_pictures = 0;

    ~Session() {
        if (created) {
            videoDecoderReleaseFrame(&decoder, &shown);
            videoDecoderClose(&decoder);
        }
        av_bsf_free(&filter);
        av_packet_free(&sample);
        av_packet_free(&following);
    }

    bool open(const AVStream *stream);
    void read_sample(const std::function<AVPacket *()> &next_packet);
    int submit();
    int receive(AVFrame *picture, const std::function<AVPacket *()> &next_packet);
};

bool HardwareVideoStream::Session::open(const AVStream *stream) {
    const AVCodecParameters *parameters = stream->codecpar;
    if (parameters->codec_id != AV_CODEC_ID_H264 || (parameters->format != AV_PIX_FMT_YUV420P && parameters->format != AV_PIX_FMT_YUVJ420P))
        return false;

    const AVBitStreamFilter *annex_b = av_bsf_get_by_name("h264_mp4toannexb");
    if (!sample || !following || !annex_b || av_bsf_alloc(annex_b, &filter) < 0 || avcodec_parameters_copy(filter->par_in, parameters) < 0)
        return false;
    filter->time_base_in = stream->time_base;
    if (av_bsf_init(filter) < 0 || filter->par_out->extradata_size <= 0)
        return false;

    time_base = stream->time_base;
    width = parameters->width;
    height = parameters->height;

    // The coded size: with the visible one, a video with B-frames stops after a few samples
    VideoDecoderConfig config{};
    config.codec = ViddecCodec_H264;
    config.width = static_cast<u32>(FFALIGN(width, 16));
    config.height = static_cast<u32>(FFALIGN(height, 16));
    config.codec_config = filter->par_out->extradata;
    config.codec_config_size = static_cast<size_t>(filter->par_out->extradata_size);
    const Result result = videoDecoderCreate(&decoder, &config);
    if (R_FAILED(result)) {
        LOG_ERROR("The video decoder of the console could not be opened for {}x{}: {:#x}", width, height, result);
        return false;
    }
    created = true;
    return true;
}

// Leaves following empty at the end of the video
void HardwareVideoStream::Session::read_sample(const std::function<AVPacket *()> &next_packet) {
    while (true) {
        const int result = av_bsf_receive_packet(filter, following);
        if (result == 0 || result == AVERROR_EOF)
            return;
        AVPacket *packet = next_packet();
        av_bsf_send_packet(filter, packet);
        av_packet_free(&packet);
    }
}

int HardwareVideoStream::Session::submit() {
    const int64_t time = sample->pts != AV_NOPTS_VALUE ? sample->pts : sample->dts;
    const s64 timestamp = time != AV_NOPTS_VALUE ? av_rescale_q(time, time_base, NANOSECONDS) : 0;
    const bool last = !following->data;
    const Result result = videoDecoderSubmit(&decoder, sample->data, static_cast<size_t>(sample->size), timestamp, last, SUBMIT_TIMEOUT_NS);
    if (result == KERNELRESULT(TimedOut))
        return AVERROR(EAGAIN);
    if (R_FAILED(result)) {
        LOG_ERROR("The video decoder of the console refused a sample: {:#x}", result);
        return AVERROR_EXTERNAL;
    }
    av_packet_unref(sample);
    all_sent = last;
    return 0;
}

int HardwareVideoStream::Session::receive(AVFrame *picture, const std::function<AVPacket *()> &next_packet) {
    av_frame_unref(picture);
    videoDecoderReleaseFrame(&decoder, &shown);

    auto progress = Clock::now();
    while (!ended) {
        const Result result = videoDecoderGetFrame(&decoder, &shown, all_sent ? PICTURE_TIMEOUT_NS : 0);
        if (R_SUCCEEDED(result)) {
            ended = shown.end_of_stream;
            if (!shown.planes[0] || !shown.planes[1]) {
                videoDecoderReleaseFrame(&decoder, &shown);
                continue;
            }
            lost_pictures = 0;
            picture->format = AV_PIX_FMT_NV12;
            picture->width = std::min(static_cast<int>(shown.width), width);
            picture->height = std::min(static_cast<int>(shown.height), height);
            for (int plane = 0; plane < 2; ++plane) {
                picture->data[plane] = const_cast<uint8_t *>(shown.planes[plane]);
                picture->linesize[plane] = static_cast<int>(shown.pitches[plane]);
            }
            picture->pts = av_rescale_q(shown.timestamp_ns, NANOSECONDS, time_base);
            picture->best_effort_timestamp = picture->pts;
            return 0;
        }
        if (result != KERNELRESULT(TimedOut)) {
            if (++lost_pictures > MAX_LOST_PICTURES) {
                LOG_ERROR("The video decoder of the console gives no pictures: {:#x}", result);
                return AVERROR_EXTERNAL;
            }
            svcSleepThread(1'000'000);
        }

        if (all_sent) {
            if (Clock::now() - progress > LAST_PICTURES_TIMEOUT)
                break;
            continue;
        }

        if (!sample->data) {
            if (!started) {
                started = true;
                read_sample(next_packet);
            }
            if (!following->data)
                break;
            av_packet_move_ref(sample, following);
            read_sample(next_packet);
        }
        const int sent = submit();
        if (sent == 0) {
            progress = Clock::now();
        } else if (sent != AVERROR(EAGAIN)) {
            return sent;
        } else if (Clock::now() - progress > STUCK_TIMEOUT) {
            LOG_ERROR("The video decoder of the console stopped taking the video");
            return AVERROR_EXTERNAL;
        }
    }
    ended = true;
    return AVERROR_EOF;
}

bool HardwareVideoStream::open(const AVStream *stream) {
    session = std::make_unique<Session>();
    if (!session->open(stream))
        session.reset();
    return is_open();
}

int HardwareVideoStream::receive(AVFrame *picture, const std::function<AVPacket *()> &next_packet) {
    return session->receive(picture, next_packet);
}

#else

struct HardwareVideoStream::Session {};

bool HardwareVideoStream::open(const AVStream *) {
    return false;
}

int HardwareVideoStream::receive(AVFrame *, const std::function<AVPacket *()> &) {
    return AVERROR_EOF;
}

#endif

HardwareVideoStream::HardwareVideoStream() = default;
HardwareVideoStream::~HardwareVideoStream() = default;

void HardwareVideoStream::close() {
    session.reset();
}
