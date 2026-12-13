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

// Float32 + ARM NEON post-unpack DSP pipeline for ATRAC9.
// LibAtrac9 computes dequantization, spectrum scaling, band extension, IMDCT
// (DCT-IV + overlap-add window), and PCM16 rounding in 64-bit double, which
// cannot use 32-bit ARM NEON (AArch32 NEON has float32x4 only). Running these
// stages in float32 with NEON keeps PCM16 output within <= 1 LSB of double
// while cutting decode CPU substantially on Cortex-A57.

#include "atrac9_fast.h"

extern "C" {
#include <band_extension.h>
#include <bit_reader.h>
#include <error_codes.h>
#include <structures.h>
#include <tables.h>
#include <unpack.h>
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define ATRAC9_USE_NEON 1
#else
#define ATRAC9_USE_NEON 0
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

struct Atrac9FastState {
    int channel_count = 0;
    alignas(16) float imdct_prev[MAX_CHANNEL_COUNT][MAX_FRAME_SAMPLES]{};
};

namespace {

alignas(16) float g_imdct_window_f[3][MAX_FRAME_SAMPLES];
alignas(16) float g_sin_tables_f[9][MAX_FRAME_SAMPLES];
alignas(16) float g_cos_tables_f[9][MAX_FRAME_SAMPLES];
alignas(16) uint16_t g_shuffle_tables[9][MAX_FRAME_SAMPLES];
alignas(16) float g_spectrum_scale_f[32];
alignas(16) float g_quant_step_f[16];
alignas(16) float g_quant_fine_step_f[16];
alignas(16) float g_bex_mode3_rate_pow2_f[16];

constexpr float g_bex_mode0_bands3[5][32] = {
    {
        0.000000e+0f, 1.988220e-1f, 2.514343e-1f, 2.960510e-1f,
        3.263550e-1f, 3.771362e-1f, 3.786926e-1f, 4.540405e-1f,
        4.877625e-1f, 5.262451e-1f, 5.447083e-1f, 5.737000e-1f,
        6.212158e-1f, 6.222839e-1f, 6.560974e-1f, 6.896667e-1f,
        7.555542e-1f, 7.677917e-1f, 7.918091e-1f, 7.971497e-1f,
        8.188171e-1f, 8.446045e-1f, 9.790649e-1f, 9.822083e-1f,
        9.846191e-1f, 9.859314e-1f, 9.863586e-1f, 9.863892e-1f,
        9.873352e-1f, 9.881287e-1f, 9.898682e-1f, 9.913330e-1f,
    },
    {
        0.000000e+0f, 9.982910e-1f, 7.592773e-2f, 7.179565e-1f,
        9.851379e-1f, 5.340271e-1f, 9.013672e-1f, 6.349182e-1f,
        7.226257e-1f, 1.948547e-1f, 7.628174e-1f, 9.873657e-1f,
        8.112183e-1f, 2.715454e-1f, 9.734192e-1f, 1.443787e-1f,
        4.640198e-1f, 3.249207e-1f, 3.790894e-1f, 8.276367e-2f,
        5.954590e-1f, 2.864380e-1f, 9.806824e-1f, 7.929077e-1f,
        6.292114e-1f, 4.887085e-1f, 2.905273e-1f, 1.301880e-1f,
        3.140869e-1f, 5.482483e-1f, 4.210815e-1f, 1.182861e-1f,
    },
    {
        0.000000e+0f, 3.155518e-2f, 8.581543e-2f, 1.364746e-1f,
        1.858826e-1f, 2.368469e-1f, 2.888184e-1f, 3.432617e-1f,
        4.012451e-1f, 4.623108e-1f, 5.271301e-1f, 5.954895e-1f,
        6.681213e-1f, 7.448425e-1f, 8.245239e-1f, 9.097290e-1f,
    },
    {
        0.000000e+0f, 4.418945e-2f, 1.303711e-1f, 2.273560e-1f,
        3.395996e-1f, 4.735718e-1f, 6.267090e-1f, 8.003845e-1f,
    },
    {
        0.000000e+0f, 2.804565e-2f, 9.683228e-2f, 1.849976e-1f,
        3.005981e-1f, 4.470520e-1f, 6.168518e-1f, 8.007813e-1f,
    },
};

constexpr float g_bex_mode0_bands4[5][16] = {
    {
        0.000000e+0f, 2.708740e-1f, 3.479614e-1f, 3.578186e-1f,
        5.083618e-1f, 5.299072e-1f, 5.819092e-1f, 6.381836e-1f,
        7.276917e-1f, 7.595520e-1f, 7.878723e-1f, 9.707336e-1f,
        9.713135e-1f, 9.736023e-1f, 9.759827e-1f, 9.832458e-1f,
    },
    {
        0.000000e+0f, 2.330627e-1f, 5.891418e-1f, 7.170410e-1f,
        2.036438e-1f, 1.613464e-1f, 6.668701e-1f, 9.481201e-1f,
        9.769897e-1f, 5.111694e-1f, 3.522644e-1f, 8.209534e-1f,
        2.933960e-1f, 9.757690e-1f, 5.289917e-1f, 4.372253e-1f,
    },
    {
        0.000000e+0f, 4.360962e-2f, 1.056519e-1f, 1.590576e-1f,
        2.078857e-1f, 2.572937e-1f, 3.082581e-1f, 3.616028e-1f,
        4.191589e-1f, 4.792175e-1f, 5.438538e-1f, 6.125183e-1f,
        6.841125e-1f, 7.589417e-1f, 8.365173e-1f, 9.148254e-1f,
    },
    {
        0.000000e+0f, 4.074097e-2f, 1.164551e-1f, 2.077026e-1f,
        3.184509e-1f, 4.532166e-1f, 6.124268e-1f, 7.932129e-1f,
    },
    {
        0.000000e+0f, 8.880615e-3f, 2.932739e-2f, 5.593872e-2f,
        8.825684e-2f, 1.259155e-1f, 1.721497e-1f, 2.270813e-1f,
        2.901611e-1f, 3.579712e-1f, 4.334106e-1f, 5.147095e-1f,
        6.023254e-1f, 6.956177e-1f, 7.952881e-1f, 8.977356e-1f,
    },
};

constexpr float g_bex_mode0_bands5[3][32] = {
    {
        0.000000e+0f, 7.379150e-2f, 1.806335e-1f, 2.687073e-1f,
        3.407898e-1f, 4.047546e-1f, 4.621887e-1f, 5.168762e-1f,
        5.703125e-1f, 6.237488e-1f, 6.763611e-1f, 7.288208e-1f,
        7.808533e-1f, 8.337708e-1f, 8.874512e-1f, 9.418030e-1f,
    },
    {
        0.000000e+0f, 7.980347e-2f, 1.615295e-1f, 1.665649e-1f,
        1.822205e-1f, 2.185669e-1f, 2.292175e-1f, 2.456665e-1f,
        2.666321e-1f, 3.306580e-1f, 3.330688e-1f, 3.765259e-1f,
        4.085083e-1f, 4.400024e-1f, 4.407654e-1f, 4.817505e-1f,
        4.924011e-1f, 5.320740e-1f, 5.893860e-1f, 6.131287e-1f,
        6.212463e-1f, 6.278076e-1f, 6.308899e-1f, 7.660828e-1f,
        7.850647e-1f, 7.910461e-1f, 7.929382e-1f, 8.038330e-1f,
        9.834900e-1f, 9.846191e-1f, 9.852295e-1f, 9.862671e-1f,
    },
    {
        0.000000e+0f, 6.084290e-1f, 3.672791e-1f, 3.151855e-1f,
        1.488953e-1f, 2.571716e-1f, 5.103455e-1f, 3.311157e-1f,
        5.426025e-2f, 4.254456e-1f, 7.998352e-1f, 7.873230e-1f,
        5.418701e-1f, 2.925110e-1f, 8.468628e-2f, 1.410522e-1f,
        9.819641e-1f, 9.609070e-1f, 3.530884e-2f, 9.729004e-2f,
        5.758362e-1f, 9.941711e-1f, 7.215576e-1f, 7.183228e-1f,
        2.028809e-1f, 9.588623e-2f, 2.032166e-1f, 1.338806e-1f,
        5.003357e-1f, 1.874390e-1f, 9.804993e-1f, 1.107788e-1f,
    },
};

constexpr float g_bex_mode2_scale[64] = {
    4.272461e-4f, 1.312256e-3f, 2.441406e-3f, 3.692627e-3f,
    4.913330e-3f, 6.134033e-3f, 7.507324e-3f, 8.972168e-3f,
    1.049805e-2f, 1.223755e-2f, 1.406860e-2f, 1.599121e-2f,
    1.800537e-2f, 2.026367e-2f, 2.264404e-2f, 2.517700e-2f,
    2.792358e-2f, 3.073120e-2f, 3.344727e-2f, 3.631592e-2f,
    3.952026e-2f, 4.275513e-2f, 4.608154e-2f, 4.968262e-2f,
    5.355835e-2f, 5.783081e-2f, 6.195068e-2f, 6.677246e-2f,
    7.196045e-2f, 7.745361e-2f, 8.319092e-2f, 8.993530e-2f,
    9.759521e-2f, 1.056213e-1f, 1.138916e-1f, 1.236267e-1f,
    1.348267e-1f, 1.470337e-1f, 1.603394e-1f, 1.755676e-1f,
    1.905823e-1f, 2.071228e-1f, 2.245178e-1f, 2.444153e-1f,
    2.658997e-1f, 2.897644e-1f, 3.146057e-1f, 3.450012e-1f,
    3.766174e-1f, 4.122620e-1f, 4.505615e-1f, 4.893799e-1f,
    5.305481e-1f, 5.731201e-1f, 6.157837e-1f, 6.580811e-1f,
    6.985168e-1f, 7.435303e-1f, 7.865906e-1f, 8.302612e-1f,
    8.718567e-1f, 9.125671e-1f, 9.575806e-1f, 9.996643e-1f,
};

constexpr float g_bex_mode3_initial[16] = {
    3.491211e-1f, 5.371094e-1f, 6.782227e-1f, 7.910156e-1f,
    9.057617e-1f, 1.024902e+0f, 1.156250e+0f, 1.290527e+0f,
    1.458984e+0f, 1.664551e+0f, 1.929688e+0f, 2.278320e+0f,
    2.831543e+0f, 3.659180e+0f, 5.257813e+0f, 8.373047e+0f,
};

constexpr double g_bex_mode3_rate_raw[16] = {
    -2.913818e-1, -2.541504e-1, -1.664429e-1, -1.476440e-1,
    -1.342163e-1, -1.220703e-1, -1.117554e-1, -1.026611e-1,
    -9.436035e-2, -8.483887e-2, -7.476807e-2, -6.304932e-2,
    -4.492188e-2, -2.447510e-2, +1.831055e-4, +4.174805e-2,
};

constexpr float g_bex_mode4_mult[8] = {
    3.610229e-2f, 1.260681e-1f, 2.227478e-1f, 3.338318e-1f,
    4.662170e-1f, 6.221313e-1f, 7.989197e-1f, 9.939575e-1f,
};

void init_float_tables_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        constexpr double pi = 3.14159265358979323846;
        for (int bits = 0; bits <= 8; ++bits) {
            const int size = 1 << bits;
            for (int i = 0; i < size; ++i) {
                const double angle = pi * (4 * i + 1) / (4 * size);
                g_sin_tables_f[bits][i] = static_cast<float>(std::sin(angle));
                g_cos_tables_f[bits][i] = static_cast<float>(std::cos(angle));
                uint32_t gray = static_cast<uint32_t>(i ^ (i >> 1));
                uint32_t rev = 0;
                for (int b = 0; b < bits; ++b) {
                    rev = (rev << 1) | (gray & 1u);
                    gray >>= 1;
                }
                g_shuffle_tables[bits][i] = static_cast<uint16_t>(rev);
            }
        }
        for (int p = 6; p <= 8; ++p) {
            const int size = 1 << p;
            double mdct[MAX_FRAME_SAMPLES];
            for (int i = 0; i < size; ++i)
                mdct[i] = (std::sin(((i + 0.5) / size - 0.5) * pi) + 1.0) * 0.5;
            for (int i = 0; i < size; ++i)
                g_imdct_window_f[p - 6][i] = static_cast<float>(mdct[i] / (mdct[size - 1 - i] * mdct[size - 1 - i] + mdct[i] * mdct[i]));
        }
        for (int i = 0; i < 32; ++i)
            g_spectrum_scale_f[i] = static_cast<float>(SpectrumScale[i]);
        for (int i = 0; i < 16; ++i) {
            g_quant_step_f[i] = static_cast<float>(QuantizerStepSize[i]);
            g_quant_fine_step_f[i] = static_cast<float>(QuantizerFineStepSize[i]);
            g_bex_mode3_rate_pow2_f[i] = static_cast<float>(std::pow(2.0, g_bex_mode3_rate_raw[i]));
        }
    });
}

// Supports both Vista's bounded 3-argument InitBitReaderCxt and upstream's 2-argument version.
template <typename Fn>
inline void init_bit_reader_compat(Fn fn, BitReaderCxt *br, const void *buf, int len) {
    if constexpr (requires { fn(br, buf, len); })
        fn(br, buf, len);
    else
        fn(br, buf);
}

#if ATRAC9_USE_NEON
inline float32x4_t vrev4_f32(float32x4_t v) {
    return vcombine_f32(vrev64_f32(vget_high_f32(v)), vrev64_f32(vget_low_f32(v)));
}

inline int16x4_t float4_to_s16(float32x4_t x) {
    const float32x4_t half = vdupq_n_f32(0.5f);
#if defined(__aarch64__)
    // Matches LibAtrac9's floor(x + 0.5) rounding + int16 saturation in 3 instructions.
    const int32x4_t rounded = vcvtmq_s32_f32(vaddq_f32(x, half));
#elif defined(__ARM_ARCH) && __ARM_ARCH >= 8
    const int32x4_t rounded = vcvtq_s32_f32(vrndmq_f32(vaddq_f32(x, half)));
#else
    const float32x4_t shifted = vaddq_f32(x, half);
    const int32x4_t trunc = vcvtq_s32_f32(shifted);
    const uint32x4_t lt = vcltq_f32(shifted, vcvtq_f32_s32(trunc));
    const int32x4_t rounded = vaddq_s32(trunc, vreinterpretq_s32_u32(lt));
#endif
    return vqmovn_s32(rounded);
}
#endif

inline void scale_range(float *dst, int start, int end, float factor) {
    int i = start;
#if ATRAC9_USE_NEON
    const float32x4_t vf = vdupq_n_f32(factor);
    for (; i + 4 <= end; i += 4)
        vst1q_f32(dst + i, vmulq_f32(vld1q_f32(dst + i), vf));
#endif
    for (; i < end; ++i)
        dst[i] *= factor;
}

void dequantize_channel(const Channel *channel, float *spectra, int frame_samples) {
    std::memset(spectra, 0, static_cast<size_t>(frame_samples) * sizeof(float));
    const int coded = channel->CodedQuantUnits;
    for (int band = 0; band < coded; ++band) {
        const int idx = QuantUnitToCoeffIndex[band];
        const int count = QuantUnitToCoeffCount[band];
        const float step = g_quant_step_f[channel->Precisions[band]];
        const float step_fine = g_quant_fine_step_f[channel->PrecisionsFine[band]];
        const int *q = channel->QuantizedSpectra + idx;
        const int *qf = channel->QuantizedSpectraFine + idx;
        float *out = spectra + idx;
        int sb = 0;
#if ATRAC9_USE_NEON
        if (count >= 4) {
            const float32x4_t vstep = vdupq_n_f32(step);
            const float32x4_t vfine = vdupq_n_f32(step_fine);
            for (; sb + 4 <= count; sb += 4) {
                const float32x4_t vc = vcvtq_f32_s32(vld1q_s32(q + sb));
                const float32x4_t vf = vcvtq_f32_s32(vld1q_s32(qf + sb));
                vst1q_f32(out + sb, vmlaq_f32(vmulq_f32(vc, vstep), vf, vfine));
            }
        }
#endif
        for (; sb < count; ++sb)
            out[sb] = static_cast<float>(q[sb]) * step + static_cast<float>(qf[sb]) * step_fine;
    }
}

void apply_intensity_stereo(const Block *block, float block_spectra[MAX_BLOCK_CHANNEL_COUNT][MAX_FRAME_SAMPLES]) {
    if (block->BlockType != Stereo)
        return;
    const int total_units = block->QuantizationUnitCount;
    const int stereo_units = block->StereoQuantizationUnit;
    if (stereo_units >= total_units)
        return;
    const int src_idx = block->PrimaryChannelIndex == 0 ? 0 : 1;
    const int dst_idx = src_idx ^ 1;
    const float *src = block_spectra[src_idx];
    float *dst = block_spectra[dst_idx];
    for (int i = stereo_units; i < total_units; ++i) {
        const int start = QuantUnitToCoeffIndex[i];
        const int end = QuantUnitToCoeffIndex[i + 1];
        if (block->JointStereoSigns[i] > 0) {
            int sb = start;
#if ATRAC9_USE_NEON
            for (; sb + 4 <= end; sb += 4)
                vst1q_f32(dst + sb, vnegq_f32(vld1q_f32(src + sb)));
#endif
            for (; sb < end; ++sb)
                dst[sb] = -src[sb];
        } else {
            std::memcpy(dst + start, src + start, static_cast<size_t>(end - start) * sizeof(float));
        }
    }
}

void scale_spectrum_channel(const Channel *channel, float *spectra) {
    const int count = channel->Block->QuantizationUnitCount;
    for (int i = 0; i < count; ++i)
        scale_range(spectra, QuantUnitToCoeffIndex[i], QuantUnitToCoeffIndex[i + 1], g_spectrum_scale_f[channel->ScaleFactors[i]]);
}

inline unsigned short rng_next(RngCxt *rng) {
    const unsigned short t = static_cast<unsigned short>(rng->StateD ^ (rng->StateD << 5));
    rng->StateD = rng->StateC;
    rng->StateC = rng->StateB;
    rng->StateB = rng->StateA;
    rng->StateA = static_cast<unsigned short>(t ^ rng->StateA ^ ((t ^ (rng->StateA >> 5)) >> 4));
    return rng->StateA;
}

void add_noise_to_spectrum(Channel *channel, float *spectra, int index, int count) {
    if (!channel->Rng.Initialized) {
        const int *sf = channel->ScaleFactors;
        const unsigned short seed = static_cast<unsigned short>(543 * (sf[8] + sf[12] + sf[15] + 1));
        const int start_val = 0x4D93 * (seed ^ (seed >> 14));
        channel->Rng.StateA = static_cast<unsigned short>(3 - start_val);
        channel->Rng.StateB = static_cast<unsigned short>(2 - start_val);
        channel->Rng.StateC = static_cast<unsigned short>(1 - start_val);
        channel->Rng.StateD = static_cast<unsigned short>(0 - start_val);
        channel->Rng.Initialized = 1;
    }
    constexpr float inv = 2.0f / 65535.0f;
    for (int i = 0; i < count; ++i)
        spectra[i + index] = static_cast<float>(rng_next(&channel->Rng)) * inv - 1.0f;
}

void apply_bex_channel(Channel *channel, float *spectra) {
    const int group_a_unit = channel->Block->QuantizationUnitCount;
    if (group_a_unit < 13 || group_a_unit >= 13 + 8)
        return;

    const BexGroup *bex_info = &BexGroupInfo[group_a_unit - 13];
    const int band_count = bex_info->BandCount;
    const int group_b_unit = bex_info->GroupBUnit;
    const int group_c_unit = bex_info->GroupCUnit;
    const int total_units = std::max(group_c_unit, 22);
    const int bex_units = total_units - group_a_unit;

    const int group_a_bin = QuantUnitToCoeffIndex[group_a_unit];
    const int group_b_bin = QuantUnitToCoeffIndex[group_b_unit];
    const int group_c_bin = QuantUnitToCoeffIndex[group_c_unit];
    const int total_bins = QuantUnitToCoeffIndex[total_units];

    // FillHighFrequencies
    for (int i = 0; i < group_b_bin - group_a_bin; ++i)
        spectra[group_a_bin + i] = spectra[group_a_bin - i - 1];
    for (int i = 0; i < group_c_bin - group_b_bin; ++i)
        spectra[group_b_bin + i] = spectra[group_b_bin - i - 1];
    for (int i = 0; i < total_bins - group_c_bin; ++i)
        spectra[group_c_bin + i] = spectra[group_c_bin - i - 1];

    const int *values = channel->BexValues;
    float scales[16]{};

    switch (channel->BexMode) {
    case 0:
        switch (band_count) {
        case 3:
            scales[0] = g_bex_mode0_bands3[0][values[0]];
            scales[1] = g_bex_mode0_bands3[1][values[0]];
            scales[2] = g_bex_mode0_bands3[2][values[1]];
            scales[3] = g_bex_mode0_bands3[3][values[2]];
            scales[4] = g_bex_mode0_bands3[4][values[3]];
            break;
        case 4:
            scales[0] = g_bex_mode0_bands4[0][values[0]];
            scales[1] = g_bex_mode0_bands4[1][values[0]];
            scales[2] = g_bex_mode0_bands4[2][values[1]];
            scales[3] = g_bex_mode0_bands4[3][values[2]];
            scales[4] = g_bex_mode0_bands4[4][values[3]];
            break;
        case 5:
            scales[0] = g_bex_mode0_bands5[0][values[0]];
            scales[1] = g_bex_mode0_bands5[1][values[1]];
            scales[2] = g_bex_mode0_bands5[2][values[1]];
            break;
        }
        scales[bex_units - 1] = g_spectrum_scale_f[channel->ScaleFactors[group_a_unit]];
        add_noise_to_spectrum(channel, spectra, QuantUnitToCoeffIndex[total_units - 1], QuantUnitToCoeffCount[total_units - 1]);
        for (int i = group_a_unit; i < total_units; ++i)
            scale_range(spectra, QuantUnitToCoeffIndex[i], QuantUnitToCoeffIndex[i + 1], scales[i - group_a_unit]);
        break;
    case 1:
        for (int i = group_a_unit; i < total_units; ++i)
            scales[i - group_a_unit] = g_spectrum_scale_f[channel->ScaleFactors[i]];
        add_noise_to_spectrum(channel, spectra, group_a_bin, total_bins - group_a_bin);
        for (int i = group_a_unit; i < total_units; ++i)
            scale_range(spectra, QuantUnitToCoeffIndex[i], QuantUnitToCoeffIndex[i + 1], scales[i - group_a_unit]);
        break;
    case 2:
        scale_range(spectra, group_a_bin, group_b_bin, g_bex_mode2_scale[values[0]]);
        scale_range(spectra, group_b_bin, group_c_bin, g_bex_mode2_scale[values[1]]);
        break;
    case 3: {
        const float rate = g_bex_mode3_rate_pow2_f[values[1]];
        float scale = g_bex_mode3_initial[values[0]];
        for (int i = group_a_bin; i < total_bins; ++i) {
            scale *= rate;
            spectra[i] *= scale;
        }
        break;
    }
    case 4: {
        const float mult = g_bex_mode4_mult[values[0]];
        scale_range(spectra, group_a_bin, group_b_bin, 0.7079468f * mult);
        scale_range(spectra, group_b_bin, group_c_bin, 0.5011902f * mult);
        scale_range(spectra, group_c_bin, total_bins, 0.3548279f * mult);
        break;
    }
    }
}

void run_imdct_f32(int bits, const float *input, float *output, float *previous) {
    const int size = 1 << bits;
    const int half = size >> 1;
    const uint16_t *shuffle = g_shuffle_tables[bits];
    const float *sin_tbl = g_sin_tables_f[bits];
    const float *cos_tbl = g_cos_tables_f[bits];
    const float *window = g_imdct_window_f[bits - 6];

    alignas(16) float dct_temp[MAX_FRAME_SAMPLES];
    alignas(16) float dct_out[MAX_FRAME_SAMPLES];

    // Pre-rotation
#if ATRAC9_USE_NEON
    for (int i = 0; i < half; i += 4) {
        const float32x4x2_t even_pair = vld2q_f32(input + i * 2);
        const float32x4x2_t tail_pair = vld2q_f32(input + size - 8 - i * 2);
        const float32x4_t a = even_pair.val[0];
        const float32x4_t b = vrev4_f32(tail_pair.val[1]);
        const float32x4_t s = vld1q_f32(sin_tbl + i);
        const float32x4_t c = vld1q_f32(cos_tbl + i);
        float32x4x2_t res;
        res.val[0] = vmlaq_f32(vmulq_f32(a, c), b, s);
        res.val[1] = vmlsq_f32(vmulq_f32(a, s), b, c);
        vst2q_f32(dct_temp + i * 2, res);
    }
#else
    const int last_index = size - 1;
    for (int i = 0; i < half; ++i) {
        const int i2 = i * 2;
        const float a = input[i2];
        const float b = input[last_index - i2];
        const float s = sin_tbl[i];
        const float c = cos_tbl[i];
        dct_temp[i2] = a * c + b * s;
        dct_temp[i2 + 1] = a * s - b * c;
    }
#endif

    // Radix-2 DCT-IV butterfly stages
    const int stage_count = bits - 1;
    for (int stage = 0; stage < stage_count; ++stage) {
        const int block_count = 1 << stage;
        const int block_size_bits = stage_count - stage;
        const int block_half_bits = block_size_bits - 1;
        const int block_size = 1 << block_size_bits;
        const int block_half = 1 << block_half_bits;
        const float *s_tbl = g_sin_tables_f[block_half_bits];
        const float *c_tbl = g_cos_tables_f[block_half_bits];

#if ATRAC9_USE_NEON
        if (block_half >= 4) {
            for (int block = 0; block < block_count; ++block) {
                float *front_base = dct_temp + block * block_size * 2;
                float *back_base = front_base + block_size;
                for (int i = 0; i < block_half; i += 4) {
                    const float32x4x2_t f = vld2q_f32(front_base + i * 2);
                    const float32x4x2_t k = vld2q_f32(back_base + i * 2);
                    const float32x4_t a = vsubq_f32(f.val[0], k.val[0]);
                    const float32x4_t b = vsubq_f32(f.val[1], k.val[1]);
                    const float32x4_t s = vld1q_f32(s_tbl + i);
                    const float32x4_t c = vld1q_f32(c_tbl + i);
                    float32x4x2_t nf, nk;
                    nf.val[0] = vaddq_f32(f.val[0], k.val[0]);
                    nf.val[1] = vaddq_f32(f.val[1], k.val[1]);
                    nk.val[0] = vmlaq_f32(vmulq_f32(a, c), b, s);
                    nk.val[1] = vmlsq_f32(vmulq_f32(a, s), b, c);
                    vst2q_f32(front_base + i * 2, nf);
                    vst2q_f32(back_base + i * 2, nk);
                }
            }
        } else if (block_half == 2) {
            const float32x2_t s = vld1_f32(s_tbl);
            const float32x2_t c = vld1_f32(c_tbl);
            for (int block = 0; block < block_count; ++block) {
                float *front_base = dct_temp + block * 8;
                float *back_base = front_base + 4;
                const float32x2x2_t f = vld2_f32(front_base);
                const float32x2x2_t k = vld2_f32(back_base);
                const float32x2_t a = vsub_f32(f.val[0], k.val[0]);
                const float32x2_t b = vsub_f32(f.val[1], k.val[1]);
                float32x2x2_t nf, nk;
                nf.val[0] = vadd_f32(f.val[0], k.val[0]);
                nf.val[1] = vadd_f32(f.val[1], k.val[1]);
                nk.val[0] = vmla_f32(vmul_f32(a, c), b, s);
                nk.val[1] = vmls_f32(vmul_f32(a, s), b, c);
                vst2_f32(front_base, nf);
                vst2_f32(back_base, nk);
            }
        } else {
            // block_half == 1, block_size == 2: process 4 adjacent blocks simultaneously via vld4q/vst4q
            const float32x4_t vs = vdupq_n_f32(s_tbl[0]);
            const float32x4_t vc = vdupq_n_f32(c_tbl[0]);
            for (int block = 0; block < block_count; block += 4) {
                float *ptr = dct_temp + block * 4;
                const float32x4x4_t v = vld4q_f32(ptr);
                const float32x4_t a = vsubq_f32(v.val[0], v.val[2]);
                const float32x4_t b = vsubq_f32(v.val[1], v.val[3]);
                float32x4x4_t out;
                out.val[0] = vaddq_f32(v.val[0], v.val[2]);
                out.val[1] = vaddq_f32(v.val[1], v.val[3]);
                out.val[2] = vmlaq_f32(vmulq_f32(a, vc), b, vs);
                out.val[3] = vmlsq_f32(vmulq_f32(a, vs), b, vc);
                vst4q_f32(ptr, out);
            }
        }
#else
        for (int block = 0; block < block_count; ++block) {
            for (int i = 0; i < block_half; ++i) {
                const int front_pos = (block * block_size + i) * 2;
                const int back_pos = front_pos + block_size;
                const float a = dct_temp[front_pos] - dct_temp[back_pos];
                const float b = dct_temp[front_pos + 1] - dct_temp[back_pos + 1];
                const float s = s_tbl[i];
                const float c = c_tbl[i];
                dct_temp[front_pos] += dct_temp[back_pos];
                dct_temp[front_pos + 1] += dct_temp[back_pos + 1];
                dct_temp[back_pos] = a * c + b * s;
                dct_temp[back_pos + 1] = a * s - b * c;
            }
        }
#endif
    }

    for (int i = 0; i < size; ++i)
        dct_out[i] = dct_temp[shuffle[i]];

    // Overlap-add window
#if ATRAC9_USE_NEON
    for (int i = 0; i < half; i += 4) {
        const float32x4_t w0 = vld1q_f32(window + i);
        const float32x4_t w1 = vld1q_f32(window + i + half);
        const float32x4_t w2 = vrev4_f32(vld1q_f32(window + size - 4 - i));
        const float32x4_t w3 = vrev4_f32(vld1q_f32(window + half - 4 - i));
        const float32x4_t d0 = vld1q_f32(dct_out + i);
        const float32x4_t d1 = vld1q_f32(dct_out + i + half);
        const float32x4_t d2 = vrev4_f32(vld1q_f32(dct_out + size - 4 - i));
        const float32x4_t d3 = vrev4_f32(vld1q_f32(dct_out + half - 4 - i));
        const float32x4_t p0 = vld1q_f32(previous + i);
        const float32x4_t p1 = vld1q_f32(previous + i + half);

        vst1q_f32(output + i, vmlaq_f32(p0, w0, d1));
        vst1q_f32(output + i + half, vnegq_f32(vmlaq_f32(p1, w1, d2)));
        vst1q_f32(previous + i, vnegq_f32(vmulq_f32(w2, d3)));
        vst1q_f32(previous + i + half, vmulq_f32(w3, d0));
    }
#else
    for (int i = 0; i < half; ++i) {
        output[i] = window[i] * dct_out[i + half] + previous[i];
        output[i + half] = window[i + half] * -dct_out[size - 1 - i] - previous[i + half];
        previous[i] = window[size - 1 - i] * -dct_out[half - i - 1];
        previous[i + half] = window[half - i - 1] * dct_out[i];
    }
#endif
}

inline int16_t round_clamp16_scalar(float x) {
    const float shifted = x + 0.5f;
    const int iv = static_cast<int>(shifted);
    const int r = iv - (shifted < static_cast<float>(iv));
    return static_cast<int16_t>(std::clamp(r, -32768, 32767));
}

void pcm_float_to_short(const float pcm[MAX_CHANNEL_COUNT][MAX_FRAME_SAMPLES], int channels, int samples, int16_t *out) {
#if ATRAC9_USE_NEON
    if (channels == 1) {
        for (int i = 0; i < samples; i += 4)
            vst1_s16(out + i, float4_to_s16(vld1q_f32(pcm[0] + i)));
        return;
    }
    if (channels == 2) {
        for (int i = 0; i < samples; i += 4) {
            int16x4x2_t stereo;
            stereo.val[0] = float4_to_s16(vld1q_f32(pcm[0] + i));
            stereo.val[1] = float4_to_s16(vld1q_f32(pcm[1] + i));
            vst2_s16(out + i * 2, stereo);
        }
        return;
    }
#endif
    int pos = 0;
    for (int s = 0; s < samples; ++s)
        for (int ch = 0; ch < channels; ++ch, ++pos)
            out[pos] = round_clamp16_scalar(pcm[ch][s]);
}

} // namespace

Atrac9FastState *atrac9_fast_create(int channel_count) {
    init_float_tables_once();
    auto *state = new Atrac9FastState();
    state->channel_count = std::clamp(channel_count, 0, MAX_CHANNEL_COUNT);
    return state;
}

void atrac9_fast_destroy(Atrac9FastState *state) {
    delete state;
}

void atrac9_fast_flush(Atrac9FastState *state) {
    if (!state)
        return;
    std::memset(state->imdct_prev, 0, sizeof(state->imdct_prev));
}

void atrac9_fast_export_prev(const Atrac9FastState *state, double (&dest)[2][256]) {
    if (!state)
        return;
    const int n = std::min(state->channel_count, 2);
    for (int ch = 0; ch < n; ++ch)
        for (int i = 0; i < MAX_FRAME_SAMPLES; ++i)
            dest[ch][i] = static_cast<double>(state->imdct_prev[ch][i]);
}

void atrac9_fast_load_prev(Atrac9FastState *state, const double (&src)[2][256]) {
    if (!state)
        return;
    const int n = std::min(state->channel_count, 2);
    for (int ch = 0; ch < n; ++ch)
        for (int i = 0; i < MAX_FRAME_SAMPLES; ++i)
            state->imdct_prev[ch][i] = static_cast<float>(src[ch][i]);
}

int atrac9_fast_decode(void *raw_handle, Atrac9FastState *state, const uint8_t *audio, int audio_bytes, int16_t *pcm_out, int *bytes_used) {
    auto *handle = static_cast<Atrac9Handle *>(raw_handle);
    Frame *frame = &handle->Frame;

    BitReaderCxt br{};
    init_bit_reader_compat(InitBitReaderCxt, &br, audio, audio_bytes);
    const At9Status status = UnpackFrame(frame, &br);
    if (status != ERR_SUCCESS)
        return status;

    const int frame_samples = frame->Config->FrameSamples;
    const int total_channels = frame->Config->ChannelCount;
    alignas(16) float pcm_f[MAX_CHANNEL_COUNT][MAX_FRAME_SAMPLES];
    alignas(16) float block_spectra[MAX_BLOCK_CHANNEL_COUNT][MAX_FRAME_SAMPLES];

    int ch_out = 0;
    for (int b = 0; b < frame->Config->ChannelConfig.BlockCount; ++b) {
        Block *block = &frame->Blocks[b];
        for (int c = 0; c < block->ChannelCount; ++c)
            dequantize_channel(&block->Channels[c], block_spectra[c], frame_samples);

        apply_intensity_stereo(block, block_spectra);

        for (int c = 0; c < block->ChannelCount; ++c)
            scale_spectrum_channel(&block->Channels[c], block_spectra[c]);

        if (block->BandExtensionEnabled && block->HasExtensionData) {
            for (int c = 0; c < block->ChannelCount; ++c)
                apply_bex_channel(&block->Channels[c], block_spectra[c]);
        }

        for (int c = 0; c < block->ChannelCount; ++c) {
            run_imdct_f32(block->Channels[c].Mdct.Bits, block_spectra[c], pcm_f[ch_out], state->imdct_prev[ch_out]);
            ++ch_out;
        }
    }

    pcm_float_to_short(pcm_f, total_channels, frame_samples, pcm_out);
    *bytes_used = br.Position / 8;
    return ERR_SUCCESS;
}
