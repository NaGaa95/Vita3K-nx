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

#include <cstdint>

namespace ngs {

struct HwBiquad {
    bool enable = false;
    // Standard biquad difference equation used by NGS:
    //   y[n] = b0*x[n] + b1*x[n-1] + b2*x[n-2] - a1*y[n-1] - a2*y[n-2]
    // Stored as rounded Q2.14 integers (scale = 16384) matching Horizon audren's
    // direct-form-II transposed coefficients (positive feedback: den = {-a1, -a2}).
    int16_t num[3] = { 16384, 0, 0 };
    int16_t den[2] = { 0, 0 };
};

struct HwVoiceParams {
    float pitch = 1.0f;
    float volume = 1.0f;
    // Source-channel to stereo-output mix factors.
    // For mono voices (channels == 1), only mix[0][0] (L) and mix[0][1] (R) apply.
    float mix[2][2] = {};
    HwBiquad biquads[2] = {};
};

struct OutputPortRef {
    const void *token = nullptr;
    int channels = 0;
    int freq = 0;
    int len = 0;
    float mix_volume = 1.0f;
    uint32_t queued_us = 0;
};

using HwVoiceHandle = int32_t;
constexpr HwVoiceHandle INVALID_HW_VOICE = -1;

// Platform audio renderer interface used to offload NGS voice resampling,
// biquad filtering, and mixing from the CPU.
class HardwareMixer {
public:
    virtual ~HardwareMixer() = default;

    virtual bool available() const = 0;
    virtual bool has_capacity(int channels) const = 0;
    virtual void begin_batch() {}
    virtual void end_batch() {}
    virtual HwVoiceHandle acquire_voice(int channels, int sample_rate, const HwVoiceParams &params) = 0;
    virtual bool submit_voice(HwVoiceHandle handle, const int16_t *pcm16, uint32_t frames,
        const HwVoiceParams &params, uint32_t lead_in_us) = 0;
    virtual void update_voice(HwVoiceHandle handle, const HwVoiceParams &params) = 0;
    virtual void set_voice_paused(HwVoiceHandle handle, bool paused) = 0;
    virtual void release_voice(HwVoiceHandle handle, bool drain) = 0;
    virtual void release_all_voices() = 0;
};

} // namespace ngs
