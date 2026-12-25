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

#include <renderer/surface_layout.h>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <vector>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace renderer::layout {

// Spreads the low 16 bits of x to the even bits
static uint32_t spread_bits(uint32_t x) {
    x &= 0x0000FFFF;
    x = (x | (x << 8)) & 0x00FF00FF;
    x = (x | (x << 4)) & 0x0F0F0F0F;
    x = (x | (x << 2)) & 0x33333333;
    x = (x | (x << 1)) & 0x55555555;
    return x;
}

// Gathers the even bits of x into the low 16 bits
static uint32_t gather_bits(uint32_t x) {
    x &= 0x55555555;
    x = (x | (x >> 1)) & 0x33333333;
    x = (x | (x >> 2)) & 0x0F0F0F0F;
    x = (x | (x >> 4)) & 0x00FF00FF;
    x = (x | (x >> 8)) & 0x0000FFFF;
    return x;
}

uint32_t swizzled_index(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    assert(std::has_single_bit(width) && std::has_single_bit(height));
    const uint32_t side = std::min(width, height);
    const uint32_t bits = std::bit_width(side) - 1;
    // Only the longer side goes past the first square, so at most one of the two is not 0
    const uint32_t square = (x >> bits) | (y >> bits);
    return (square << (2 * bits)) | (spread_bits(x & (side - 1)) << 1) | spread_bits(y & (side - 1));
}

uint32_t pixel_index(const Image &image, uint32_t x, uint32_t y) {
    switch (image.type) {
    case Type::Linear:
        return y * image.stride + x;
    case Type::Tiled:
        return tiled_index(x, y, image.stride);
    case Type::Swizzled:
        return swizzled_index(x, y, image.width, image.height);
    }
    return 0;
}

#if defined(__ARM_NEON)
// Copies 4x4 pixels of a swizzled image, which are one after the other in it, to four rows
template <size_t PixelBytes>
static void copy_block(const uint8_t *block, uint8_t *linear, uint32_t linear_stride) {
    if constexpr (PixelBytes == 1) {
        const uint8x8x2_t pairs = vuzp_u8(vld1_u8(block), vld1_u8(block + 8));
        const uint16x4x2_t rows = vuzp_u16(vreinterpret_u16_u8(pairs.val[0]), vreinterpret_u16_u8(pairs.val[1]));
        for (size_t half = 0; half < 2; half++) {
            const uint32x2_t two_rows = vreinterpret_u32_u16(rows.val[half]);
            const uint32_t first = vget_lane_u32(two_rows, 0);
            const uint32_t second = vget_lane_u32(two_rows, 1);
            std::memcpy(linear + half * 2 * linear_stride, &first, sizeof(first));
            std::memcpy(linear + (half * 2 + 1) * linear_stride, &second, sizeof(second));
        }
    } else if constexpr (PixelBytes == 2) {
        const uint16x8x2_t pairs = vuzpq_u16(vreinterpretq_u16_u8(vld1q_u8(block)), vreinterpretq_u16_u8(vld1q_u8(block + 16)));
        const uint32x4x2_t rows = vuzpq_u32(vreinterpretq_u32_u16(pairs.val[0]), vreinterpretq_u32_u16(pairs.val[1]));
        for (size_t half = 0; half < 2; half++) {
            const uint8x16_t two_rows = vreinterpretq_u8_u32(rows.val[half]);
            vst1_u8(linear + half * 2 * linear_stride, vget_low_u8(two_rows));
            vst1_u8(linear + (half * 2 + 1) * linear_stride, vget_high_u8(two_rows));
        }
    } else if constexpr (PixelBytes == 4) {
        for (size_t row = 0; row < 4; row += 2) {
            const uint32x4x2_t rows = vuzpq_u32(vreinterpretq_u32_u8(vld1q_u8(block + row * 8)), vreinterpretq_u32_u8(vld1q_u8(block + row * 8 + 32)));
            vst1q_u8(linear + row * linear_stride, vreinterpretq_u8_u32(rows.val[0]));
            vst1q_u8(linear + (row + 1) * linear_stride, vreinterpretq_u8_u32(rows.val[1]));
        }
    } else {
        for (size_t row = 0; row < 4; row += 2) {
            for (size_t half = 0; half < 2; half++) {
                const uint8_t *const pixels = block + row * 16 + half * 64;
                uint8_t *const out = linear + row * linear_stride + half * 16;
                const uint8x16_t left = vld1q_u8(pixels);
                const uint8x16_t right = vld1q_u8(pixels + 16);
                vst1q_u8(out, vcombine_u8(vget_low_u8(left), vget_low_u8(right)));
                vst1q_u8(out + linear_stride, vcombine_u8(vget_high_u8(left), vget_high_u8(right)));
            }
        }
    }
}
#endif

// The place of a pixel in a swizzled image is the sum of a part for its column and one for its row, so each part is only
// computed once
template <size_t PixelBytes, bool ToLinear, typename GuestPtr, typename LinearPtr>
static void copy_swizzled(const Image &image, GuestPtr guest, LinearPtr linear, uint32_t linear_stride, const Rect &rect) {
#if defined(__ARM_NEON)
    if constexpr (ToLinear && PixelBytes <= 8 && PixelBytes != 3) {
        if (std::min(image.width, image.height) >= 4 && (rect.x | rect.y | rect.width | rect.height) % 4 == 0) {
            std::vector<uint32_t> blocks(rect.width / 4);
            for (uint32_t i = 0; i < blocks.size(); i++)
                blocks[i] = swizzled_index(rect.x + i * 4, 0, image.width, image.height) * static_cast<uint32_t>(PixelBytes);

            for (uint32_t y = rect.y; y < rect.y + rect.height; y += 4) {
                const uint8_t *const guest_rows = guest + static_cast<size_t>(swizzled_index(0, y, image.width, image.height)) * PixelBytes;
                uint8_t *linear_rows = linear + static_cast<size_t>(y) * linear_stride + static_cast<size_t>(rect.x) * PixelBytes;
                for (const uint32_t block : blocks) {
                    copy_block<PixelBytes>(guest_rows + block, linear_rows, linear_stride);
                    linear_rows += 4 * PixelBytes;
                }
            }
            return;
        }
    }
#endif
    std::vector<uint32_t> columns(rect.width);
    for (uint32_t x = 0; x < rect.width; x++)
        columns[x] = swizzled_index(rect.x + x, 0, image.width, image.height) * static_cast<uint32_t>(PixelBytes);

    for (uint32_t y = rect.y; y < rect.y + rect.height; y++) {
        const GuestPtr guest_row = guest + static_cast<size_t>(swizzled_index(0, y, image.width, image.height)) * PixelBytes;
        const LinearPtr linear_row = linear + static_cast<size_t>(y) * linear_stride + static_cast<size_t>(rect.x) * PixelBytes;
        for (uint32_t x = 0; x < rect.width; x++) {
            if constexpr (ToLinear)
                std::memcpy(linear_row + x * PixelBytes, guest_row + columns[x], PixelBytes);
            else
                std::memcpy(guest_row + columns[x], linear_row + x * PixelBytes, PixelBytes);
        }
    }
}

// Copies the pixels of rect between guest and linear, to linear when ToLinear is true. Linear rows
// and the 32 pixel rows of a tile are contiguous in guest memory. Swizzled pixels are copied one at
// a time in guest order, so only the first width * height pixels of guest are touched.
template <bool ToLinear, typename GuestPtr, typename LinearPtr>
static void copy(const Image &image, GuestPtr guest, LinearPtr linear, uint32_t linear_stride, const Rect &rect) {
    const uint32_t bpp = image.bytes_per_pixel;
    const auto copy_pixels = [&](uint32_t guest_index, uint32_t x, uint32_t y, uint32_t count) {
        const size_t guest_offset = static_cast<size_t>(guest_index) * bpp;
        const size_t linear_offset = static_cast<size_t>(y) * linear_stride + static_cast<size_t>(x) * bpp;
        if constexpr (ToLinear)
            std::memcpy(linear + linear_offset, guest + guest_offset, static_cast<size_t>(count) * bpp);
        else
            std::memcpy(guest + guest_offset, linear + linear_offset, static_cast<size_t>(count) * bpp);
    };

    const uint32_t x_end = rect.x + rect.width;
    const uint32_t y_end = rect.y + rect.height;
    if (image.type == Type::Swizzled) {
        if (std::has_single_bit(image.width) && std::has_single_bit(image.height)) {
            switch (bpp) {
            case 1: return copy_swizzled<1, ToLinear>(image, guest, linear, linear_stride, rect);
            case 2: return copy_swizzled<2, ToLinear>(image, guest, linear, linear_stride, rect);
            case 3: return copy_swizzled<3, ToLinear>(image, guest, linear, linear_stride, rect);
            case 4: return copy_swizzled<4, ToLinear>(image, guest, linear, linear_stride, rect);
            case 8: return copy_swizzled<8, ToLinear>(image, guest, linear, linear_stride, rect);
            case 16: return copy_swizzled<16, ToLinear>(image, guest, linear, linear_stride, rect);
            default: break;
            }
        }

        const uint32_t side = std::min(image.width, image.height);
        const uint32_t bits = std::bit_width(side) - 1;
        const uint32_t count = image.width * image.height;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t x = gather_bits(i >> 1) & (side - 1);
            uint32_t y = gather_bits(i) & (side - 1);
            const uint32_t square = (i >> (2 * bits)) << bits;
            if (image.width >= image.height)
                x |= square;
            else
                y |= square;
            if (x >= rect.x && x < x_end && y >= rect.y && y < y_end)
                copy_pixels(i, x, y, 1);
        }
        return;
    }

    for (uint32_t y = rect.y; y < y_end; y++) {
        switch (image.type) {
        case Type::Linear:
            copy_pixels(y * image.stride + rect.x, rect.x, y, rect.width);
            break;
        case Type::Tiled:
            for (uint32_t x = rect.x; x < x_end;) {
                const uint32_t span = std::min(TILE_SIZE - x % TILE_SIZE, x_end - x);
                copy_pixels(tiled_index(x, y, image.stride), x, y, span);
                x += span;
            }
            break;
        case Type::Swizzled:
            break;
        }
    }
}

void to_linear(const Image &image, const uint8_t *guest, uint8_t *linear, uint32_t linear_stride, const Rect &rect) {
    copy<true>(image, guest, linear, linear_stride, rect);
}

void from_linear(const Image &image, uint8_t *guest, const uint8_t *linear, uint32_t linear_stride, const Rect &rect) {
    copy<false>(image, guest, linear, linear_stride, rect);
}

} // namespace renderer::layout
