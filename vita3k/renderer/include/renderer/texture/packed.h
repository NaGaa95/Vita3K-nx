// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// Licensed under GPLv2 or any later version.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace renderer::texture {

enum class PackedColorOrder {
    ABGR,
    ARGB,
    RGBA,
    BGRA
};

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
