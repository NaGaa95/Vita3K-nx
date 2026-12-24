// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// Licensed under GPLv2 or any later version.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace renderer::texture {

inline float half_to_float(uint16_t value) {
    const uint32_t sign = uint32_t(value & 0x8000) << 16;
    const uint32_t exponent = (value >> 10) & 31;
    const uint32_t mantissa = value & 1023;
    if (exponent == 0) {
        const float magnitude = std::ldexp(float(mantissa), -24);
        return sign ? -magnitude : magnitude;
    }
    const uint32_t bits = sign | ((exponent == 31 ? 255 : exponent + 112) << 23) | (mantissa << 13);
    return std::bit_cast<float>(bits);
}

inline uint32_t half_to_unsigned_f10(uint16_t value) {
    if ((value & 0x7c00) == 0x7c00 && (value & 0x3ff))
        return 0x3e0 | std::max(1U, uint32_t(value & 0x3ff) >> 5);
    if (value & 0x8000)
        return 0;
    // The exponent bias is unchanged; round the five discarded mantissa bits to even.
    return (uint32_t(value) + 15 + ((value >> 5) & 1)) >> 5;
}

inline uint32_t half_to_unorm2(uint16_t value) {
    // Decided on the bits, as half_to_float would decide them: negatives, NaN,
    // zero and denormals (all far below 1/6) give 0; +inf and 1.0 up give 3.
    // A surface-sync repack calls this per pixel, and the denormal path through
    // ldexp cost more than the rest of the repack (an alpha of 0 is common).
    if (value & 0x8000)
        return 0;
    const uint32_t exponent = (value >> 10) & 31;
    if (exponent == 0)
        return 0;
    if (exponent == 31)
        return (value & 0x3ff) ? 0 : 3;
    if (value >= 0x3c00)
        return 3;
    const float decoded = std::bit_cast<float>(((exponent + 112) << 23) | (uint32_t(value & 1023) << 13));
    return uint32_t(decoded * 3.0f + 0.5f);
}

enum class PackedColorOrder {
    ABGR,
    ARGB,
    RGBA,
    BGRA
};

inline uint32_t pack_u2f10f10f10(const std::array<uint16_t, 4> &rgba, PackedColorOrder order) {
    const uint32_t r = half_to_unsigned_f10(rgba[0]);
    const uint32_t g = half_to_unsigned_f10(rgba[1]);
    const uint32_t b = half_to_unsigned_f10(rgba[2]);
    const uint32_t a = half_to_unorm2(rgba[3]);
    switch (order) {
    case PackedColorOrder::ABGR:
        return r | (g << 10) | (b << 20) | (a << 30);
    case PackedColorOrder::ARGB:
        return b | (g << 10) | (r << 20) | (a << 30);
    case PackedColorOrder::RGBA:
        return a | (b << 2) | (g << 12) | (r << 22);
    case PackedColorOrder::BGRA:
        return a | (r << 2) | (g << 12) | (b << 22);
    }
    return 0;
}

inline uint32_t pack_rgb9e5(float r, float g, float b) {
    const auto clamp = [](float value) {
        return value > 0.0f ? std::min(value, 65408.0f) : 0.0f;
    };
    r = clamp(r);
    g = clamp(g);
    b = clamp(b);
    const float maximum = std::max({ r, g, b });
    if (maximum == 0.0f)
        return 0;

    const int exponent = int(std::bit_cast<uint32_t>(maximum) >> 23) - 127;
    int shared_exponent = std::max(-16, exponent) + 16;
    float scale = std::ldexp(1.0f, shared_exponent - 24);
    if (uint32_t(maximum / scale + 0.5f) == 512) {
        ++shared_exponent;
        scale *= 2.0f;
    }
    return uint32_t(r / scale + 0.5f)
        | (uint32_t(g / scale + 0.5f) << 9)
        | (uint32_t(b / scale + 0.5f) << 18)
        | (uint32_t(shared_exponent) << 27);
}

inline uint32_t pack_se5m9m9m9(const std::array<uint16_t, 4> &rgba, bool swap_rb) {
    return pack_rgb9e5(half_to_float(rgba[swap_rb ? 2 : 0]), half_to_float(rgba[1]), half_to_float(rgba[swap_rb ? 0 : 2]));
}

#if defined(__ARM_NEON)
// The vector versions of the functions above, with the same results.
inline float32x4_t half_to_float(const uint16x4_t value) {
#if defined(__aarch64__)
    return vcvt_f32_f16(vreinterpret_f16_u16(value));
#else
    // the instruction is there too, but not in what the compiler offers without -mfp16-format
    const uint32x4_t sign = vshll_n_u16(vand_u16(value, vdup_n_u16(0x8000)), 16);
    const uint32x4_t magnitude = vmovl_u16(vand_u16(value, vdup_n_u16(0x7fff)));
    const uint32x4_t rebias = vdupq_n_u32(112U << 23);
    const uint32x4_t special = vandq_u32(vcgeq_u32(magnitude, vdupq_n_u32(0x7c00)), rebias);
    const uint32x4_t normal = vaddq_u32(vaddq_u32(vshlq_n_u32(magnitude, 13), rebias), special);
    const float32x4_t denormal = vmulq_n_f32(vcvtq_f32_u32(magnitude), 0x1p-24f);
    const uint32x4_t bits = vbslq_u32(vcltq_u32(magnitude, vdupq_n_u32(0x400)), vreinterpretq_u32_f32(denormal), normal);
    return vreinterpretq_f32_u32(vorrq_u32(bits, sign));
#endif
}

inline uint16x8_t half_to_unsigned_f10(const uint16x8_t value) {
    const uint16x8_t is_nan = vcgtq_u16(vandq_u16(value, vdupq_n_u16(0x7fff)), vdupq_n_u16(0x7c00));
    const uint16x8_t nan = vorrq_u16(vdupq_n_u16(0x3e0), vmaxq_u16(vshrq_n_u16(vandq_u16(value, vdupq_n_u16(0x3ff)), 5), vdupq_n_u16(1)));
    const uint16x8_t odd = vandq_u16(vshrq_n_u16(value, 5), vdupq_n_u16(1));
    const uint16x8_t rounded = vshrq_n_u16(vaddq_u16(vaddq_u16(value, vdupq_n_u16(15)), odd), 5);
    const uint16x8_t positive = vcltq_u16(value, vdupq_n_u16(0x8000));
    return vbslq_u16(is_nan, nan, vandq_u16(rounded, positive));
}

inline uint16x8_t half_to_unorm2(const uint16x8_t value) {
    // the smallest halves that give 1, 2 and 3, negative values and NaN are above infinity
    const uint16x8_t valid = vcleq_u16(value, vdupq_n_u16(0x7c00));
    const uint16x8_t steps = vaddq_u16(vaddq_u16(vcgeq_u16(value, vdupq_n_u16(0x3156)), vcgeq_u16(value, vdupq_n_u16(0x3800))), vcgeq_u16(value, vdupq_n_u16(0x3aab)));
    // each comparison gives -1
    return vandq_u16(vsubq_u16(vdupq_n_u16(0), steps), valid);
}

inline uint32x4_t pack_rgb9e5(float32x4_t r, float32x4_t g, float32x4_t b) {
    const float32x4_t zero = vdupq_n_f32(0.0f);
    const auto clamp = [&](const float32x4_t value) {
        return vbslq_f32(vcgtq_f32(value, zero), vminq_f32(value, vdupq_n_f32(65408.0f)), zero);
    };
    r = clamp(r);
    g = clamp(g);
    b = clamp(b);
    const float32x4_t maximum = vmaxq_f32(vmaxq_f32(r, g), b);
    const float32x4_t half = vdupq_n_f32(0.5f);
    const int32x4_t exponent = vsubq_s32(vreinterpretq_s32_u32(vshrq_n_u32(vreinterpretq_u32_f32(maximum), 23)), vdupq_n_s32(127));
    int32x4_t shared_exponent = vaddq_s32(vmaxq_s32(exponent, vdupq_n_s32(-16)), vdupq_n_s32(16));
    // multiplying by a power of two is as exact as the division
    const auto inverse_scale = [](const int32x4_t shared) {
        return vreinterpretq_f32_s32(vshlq_n_s32(vsubq_s32(vdupq_n_s32(127 + 24), shared), 23));
    };
    const uint32x4_t overflow = vceqq_u32(vcvtq_u32_f32(vaddq_f32(vmulq_f32(maximum, inverse_scale(shared_exponent)), half)), vdupq_n_u32(512));
    shared_exponent = vsubq_s32(shared_exponent, vreinterpretq_s32_u32(overflow));
    const float32x4_t scale = inverse_scale(shared_exponent);
    const auto mantissa = [&](const float32x4_t value) {
        return vcvtq_u32_f32(vaddq_f32(vmulq_f32(value, scale), half));
    };
    uint32x4_t packed = vorrq_u32(mantissa(r), vshlq_n_u32(mantissa(g), 9));
    packed = vorrq_u32(packed, vshlq_n_u32(mantissa(b), 18));
    packed = vorrq_u32(packed, vshlq_n_u32(vreinterpretq_u32_s32(shared_exponent), 27));
    return vandq_u32(packed, vcgtq_f32(maximum, zero));
}
#endif

// Packs a row of RGBA16F pixels.
inline void pack_u2f10f10f10_row(uint8_t *dst, const uint8_t *src, const size_t count, const PackedColorOrder order) {
    size_t i = 0;
#if defined(__ARM_NEON)
    const bool alpha_first = order == PackedColorOrder::RGBA || order == PackedColorOrder::BGRA;
    const bool red_first = order == PackedColorOrder::ABGR || order == PackedColorOrder::BGRA;
    for (; i + 8 <= count; i += 8) {
        const uint16x8x4_t rgba = vld4q_u16(reinterpret_cast<const uint16_t *>(src + i * 8));
        const uint16x8_t first = half_to_unsigned_f10(rgba.val[red_first ? 0 : 2]);
        const uint16x8_t second = half_to_unsigned_f10(rgba.val[1]);
        const uint16x8_t third = half_to_unsigned_f10(rgba.val[red_first ? 2 : 0]);
        const uint16x8_t alpha = half_to_unorm2(rgba.val[3]);
        const auto pack = [&](const uint16x4_t a, const uint16x4_t b, const uint16x4_t c, const uint16x4_t d) {
            const uint32x4_t color = vorrq_u32(vorrq_u32(vmovl_u16(a), vshll_n_u16(b, 10)), vshlq_n_u32(vmovl_u16(c), 20));
            return alpha_first ? vorrq_u32(vshlq_n_u32(color, 2), vmovl_u16(d)) : vorrq_u32(color, vshlq_n_u32(vmovl_u16(d), 30));
        };
        vst1q_u8(dst + i * 4, vreinterpretq_u8_u32(pack(vget_low_u16(first), vget_low_u16(second), vget_low_u16(third), vget_low_u16(alpha))));
        vst1q_u8(dst + i * 4 + 16, vreinterpretq_u8_u32(pack(vget_high_u16(first), vget_high_u16(second), vget_high_u16(third), vget_high_u16(alpha))));
    }
#endif
    for (; i < count; i++) {
        std::array<uint16_t, 4> rgba;
        memcpy(rgba.data(), src + i * sizeof(rgba), sizeof(rgba));
        const uint32_t packed = pack_u2f10f10f10(rgba, order);
        memcpy(dst + i * sizeof(packed), &packed, sizeof(packed));
    }
}

inline void pack_se5m9m9m9_row(uint8_t *dst, const uint8_t *src, const size_t count, const bool swap_rb) {
    size_t i = 0;
#if defined(__ARM_NEON)
    for (; i + 4 <= count; i += 4) {
        const uint16x4x4_t rgba = vld4_u16(reinterpret_cast<const uint16_t *>(src + i * 8));
        const float32x4_t r = half_to_float(rgba.val[0]);
        const float32x4_t g = half_to_float(rgba.val[1]);
        const float32x4_t b = half_to_float(rgba.val[2]);
        vst1q_u8(dst + i * 4, vreinterpretq_u8_u32(swap_rb ? pack_rgb9e5(b, g, r) : pack_rgb9e5(r, g, b)));
    }
#endif
    for (; i < count; i++) {
        std::array<uint16_t, 4> rgba;
        memcpy(rgba.data(), src + i * sizeof(rgba), sizeof(rgba));
        const uint32_t packed = pack_se5m9m9m9(rgba, swap_rb);
        memcpy(dst + i * sizeof(packed), &packed, sizeof(packed));
    }
}

// Packs a row of RGBA8 pixels to three bytes, red or blue first.
inline void pack_u8u8u8_row(uint8_t *dst, const uint8_t *src, const size_t count, const bool swap_rb) {
    const size_t first = swap_rb ? 2 : 0;
    const size_t last = swap_rb ? 0 : 2;
    size_t i = 0;
#if defined(__ARM_NEON)
    for (; i + 16 <= count; i += 16) {
        const uint8x16x4_t pixels = vld4q_u8(src + i * 4);
        const uint8x16x3_t packed{ pixels.val[first], pixels.val[1], pixels.val[last] };
        vst3q_u8(dst + i * 3, packed);
    }
#endif
    for (; i < count; i++) {
        dst[i * 3] = src[i * 4 + first];
        dst[i * 3 + 1] = src[i * 4 + 1];
        dst[i * 3 + 2] = src[i * 4 + last];
    }
}

// Copies a row of pixels with their channels in another order, also in place: channel i of the copy is channel ORDER[i]
// of the source.
template <std::array<uint8_t, 4> ORDER, typename T>
void copy_channels_row(T *dst, const T *src, const size_t count) {
    size_t i = 0;
#if defined(__ARM_NEON)
    if constexpr (sizeof(T) == 1) {
        for (; i + 16 <= count; i += 16) {
            const uint8x16x4_t pixels = vld4q_u8(src + i * 4);
            const uint8x16x4_t copy{ pixels.val[ORDER[0]], pixels.val[ORDER[1]], pixels.val[ORDER[2]], pixels.val[ORDER[3]] };
            vst4q_u8(dst + i * 4, copy);
        }
    } else if constexpr (sizeof(T) == 2) {
        for (; i + 8 <= count; i += 8) {
            const uint16x8x4_t pixels = vld4q_u16(src + i * 4);
            const uint16x8x4_t copy{ pixels.val[ORDER[0]], pixels.val[ORDER[1]], pixels.val[ORDER[2]], pixels.val[ORDER[3]] };
            vst4q_u16(dst + i * 4, copy);
        }
    }
#endif
    for (; i < count; i++) {
        const std::array<T, 4> pixel{ src[i * 4], src[i * 4 + 1], src[i * 4 + 2], src[i * 4 + 3] };
        for (size_t channel = 0; channel < 4; channel++)
            dst[i * 4 + channel] = pixel[ORDER[channel]];
    }
}

// The same for pixels of two channels, which are swapped.
template <typename T>
void swap_channels_row(T *dst, const T *src, const size_t count) {
    size_t i = 0;
#if defined(__ARM_NEON)
    if constexpr (sizeof(T) == 1) {
        for (; i + 8 <= count; i += 8)
            vst1q_u8(dst + i * 2, vrev16q_u8(vld1q_u8(src + i * 2)));
    } else if constexpr (sizeof(T) == 2) {
        for (; i + 4 <= count; i += 4)
            vst1q_u16(dst + i * 2, vrev32q_u16(vld1q_u16(src + i * 2)));
    }
#endif
    for (; i < count; i++) {
        const T first = src[i * 2];
        dst[i * 2] = src[i * 2 + 1];
        dst[i * 2 + 1] = first;
    }
}

} // namespace renderer::texture
