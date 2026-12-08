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

#include <renderer/texture/packed.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>

namespace renderer::texture {

constexpr uint32_t SURFACE_TILE_SIZE = 32;

// to the component order of the images
inline void copy_rgba8_to_shader_order(uint8_t *dst, const uint8_t *src, uint32_t count, PackedColorOrder order) {
    if (order == PackedColorOrder::ABGR) {
        memcpy(dst, src, count * sizeof(uint32_t));
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t texel;
        memcpy(&texel, src + i * sizeof(texel), sizeof(texel));
        if (order == PackedColorOrder::ARGB)
            texel = (texel & 0xFF00FF00U) | ((texel & 0xFFU) << 16) | ((texel >> 16) & 0xFFU);
        else if (order == PackedColorOrder::RGBA)
            texel = (texel << 24) | ((texel & 0xFF00U) << 8) | ((texel >> 8) & 0xFF00U) | (texel >> 24);
        else
            texel = std::rotr(texel, 8);
        memcpy(dst + i * sizeof(texel), &texel, sizeof(texel));
    }
}

// reads a rectangle of an U8U8U8U8 surface from guest memory, as tightly packed rows
inline void read_rgba8_surface(uint8_t *dst, const uint8_t *src, uint32_t stride_bytes, bool is_tiled, PackedColorOrder order,
    uint32_t left, uint32_t top, uint32_t width, uint32_t height) {
    const uint32_t right = left + width;
    for (uint32_t row = top; row < top + height; row++) {
        uint8_t *const dst_row = dst + size_t(row - top) * width * sizeof(uint32_t);
        if (!is_tiled) {
            copy_rgba8_to_shader_order(dst_row, src + size_t(row) * stride_bytes + left * sizeof(uint32_t), width, order);
            continue;
        }
        const uint8_t *const tiles = src + size_t(row / SURFACE_TILE_SIZE) * SURFACE_TILE_SIZE * stride_bytes + row % SURFACE_TILE_SIZE * SURFACE_TILE_SIZE * sizeof(uint32_t);
        for (uint32_t x = left; x < right; x += SURFACE_TILE_SIZE - x % SURFACE_TILE_SIZE) {
            copy_rgba8_to_shader_order(dst_row + (x - left) * sizeof(uint32_t),
                tiles + (size_t(x / SURFACE_TILE_SIZE) * SURFACE_TILE_SIZE * SURFACE_TILE_SIZE + x % SURFACE_TILE_SIZE) * sizeof(uint32_t),
                std::min(SURFACE_TILE_SIZE - x % SURFACE_TILE_SIZE, right - x), order);
        }
    }
}

} // namespace renderer::texture
