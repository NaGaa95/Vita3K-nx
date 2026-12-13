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

#include <deko3d.h>

#include <gxm/types.h>

#include <array>
#include <cstdint>

namespace renderer::deko3d {

using Swizzle = std::array<DkImageSwizzle, 4>;

static constexpr Swizzle rgba_mapping = { DkImageSwizzle_Red, DkImageSwizzle_Green, DkImageSwizzle_Blue, DkImageSwizzle_Alpha };

// given the swizzle of the color surface (written as rgba, framebuffers have no swizzle)
// and the swizzle of the texture reading from it, return the swizzle the texture should use
Swizzle color_to_texture_swizzle(const Swizzle &swizzle_color, const Swizzle &swizzle_texture);

struct VertexAttribFormat {
    DkVtxAttribSize size;
    DkVtxAttribType type;
};

VertexAttribFormat translate_attribute_format(SceGxmAttributeFormat format, unsigned int component_count, bool is_integer, bool is_signed);
DkBlendFactor translate_blend_factor(const SceGxmBlendFactor blend_factor);
DkBlendOp translate_blend_func(const SceGxmBlendFunc blend_func);
DkPrimitive translate_primitive(SceGxmPrimitiveType primitive);
DkCompareOp translate_depth_func(SceGxmDepthFunc depth_func);
DkPolygonMode translate_polygon_mode(SceGxmPolygonMode polygon_mode);
DkFace translate_cull_mode(SceGxmCullMode cull_mode);
DkCompareOp translate_stencil_func(SceGxmStencilFunc stencil_func);
DkStencilOp translate_stencil_op(SceGxmStencilOp stencil_op);
DkIdxFormat translate_index_format(SceGxmIndexFormat format);

namespace color {
DkImageFormat translate_surface_format(SceGxmColorBaseFormat base_format);
Swizzle translate_swizzle(SceGxmColorFormat format);
} // namespace color

namespace texture {
DkImageFormat translate_format(SceGxmTextureBaseFormat base_format);
Swizzle translate_swizzle(SceGxmTextureFormat format);
DkWrapMode translate_address_mode(SceGxmTextureAddrMode src);
DkFilter translate_filter(SceGxmTextureFilter src);
DkMipFilter translate_mip_filter(bool mip_filter);
} // namespace texture

uint32_t get_bytes_per_block(DkImageFormat format); // bytes per pixel for uncompressed formats
uint32_t get_block_height(DkImageFormat format);
uint32_t get_component_count(DkImageFormat format);
uint32_t get_first_component_bits(DkImageFormat format); // red, or depth for depth formats
bool is_integer_format(DkImageFormat format);
bool is_non_filterable_float_format(DkImageFormat format);
DkImageFormat linear_to_srgb(DkImageFormat format);
DkImageFormat srgb_to_linear(DkImageFormat format);
bool can_render(DkImageFormat format);
bool can_blit(DkImageFormat format);

} // namespace renderer::deko3d
