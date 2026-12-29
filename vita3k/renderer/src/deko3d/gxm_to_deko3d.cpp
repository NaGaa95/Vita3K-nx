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

#include <renderer/deko3d/gxm_to_deko3d.h>

#include <gxm/functions.h>
#include <renderer/color_store.h>
#include <renderer/functions.h>
#include <util/log.h>

namespace renderer::deko3d {

static bool is_channel(DkImageSwizzle component) {
    return component >= DkImageSwizzle_Red && component <= DkImageSwizzle_Alpha;
}

Swizzle color_to_texture_swizzle(const Swizzle &swizzle_color, const Swizzle &swizzle_texture) {
    Swizzle result;
    for (int i = 0; i < 4; i++) {
        const DkImageSwizzle component = swizzle_texture[i];
        if (!is_channel(component)) {
            result[i] = component;
        } else {
            result[i] = DkImageSwizzle_Zero;
            // look in the color swizzle if there is a component writing to the same channel
            for (int j = 0; j < 4; j++) {
                if (component == swizzle_color[j])
                    result[i] = static_cast<DkImageSwizzle>(DkImageSwizzle_Red + j);
            }
        }
    }
    return result;
}

// channel_map[c] is the channel that holds, in the new order, what channel c held
static Swizzle remap_channels(const Swizzle &swizzle, const Swizzle &channel_map) {
    Swizzle result;
    for (int i = 0; i < 4; i++)
        result[i] = is_channel(swizzle[i]) ? channel_map[swizzle[i] - DkImageSwizzle_Red] : swizzle[i];
    return result;
}

VertexAttribFormat translate_attribute_format(SceGxmAttributeFormat format, unsigned int component_count, bool is_integer, bool is_signed) {
    if (component_count == 0 || component_count > 4 || format > SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED) {
        LOG_ERROR("Unsupported attribute format {}x{}", log_hex(format), component_count);
        return { DkVtxAttribSize_1x32, DkVtxAttribType_Float };
    }

    static constexpr DkVtxAttribSize sizes_8[] = { DkVtxAttribSize_1x8, DkVtxAttribSize_2x8, DkVtxAttribSize_3x8, DkVtxAttribSize_4x8 };
    static constexpr DkVtxAttribSize sizes_16[] = { DkVtxAttribSize_1x16, DkVtxAttribSize_2x16, DkVtxAttribSize_3x16, DkVtxAttribSize_4x16 };
    static constexpr DkVtxAttribSize sizes_32[] = { DkVtxAttribSize_1x32, DkVtxAttribSize_2x32, DkVtxAttribSize_3x32, DkVtxAttribSize_4x32 };
    const unsigned int idx = component_count - 1;

    switch (format) {
    case SCE_GXM_ATTRIBUTE_FORMAT_U8:
        return { sizes_8[idx], is_integer ? DkVtxAttribType_Uint : DkVtxAttribType_Uscaled };
    case SCE_GXM_ATTRIBUTE_FORMAT_S8:
        return { sizes_8[idx], is_integer ? DkVtxAttribType_Sint : DkVtxAttribType_Sscaled };
    case SCE_GXM_ATTRIBUTE_FORMAT_U16:
        return { sizes_16[idx], is_integer ? DkVtxAttribType_Uint : DkVtxAttribType_Uscaled };
    case SCE_GXM_ATTRIBUTE_FORMAT_S16:
        return { sizes_16[idx], is_integer ? DkVtxAttribType_Sint : DkVtxAttribType_Sscaled };
    case SCE_GXM_ATTRIBUTE_FORMAT_U8N:
        return { sizes_8[idx], DkVtxAttribType_Unorm };
    case SCE_GXM_ATTRIBUTE_FORMAT_S8N:
        return { sizes_8[idx], DkVtxAttribType_Snorm };
    case SCE_GXM_ATTRIBUTE_FORMAT_U16N:
        return { sizes_16[idx], DkVtxAttribType_Unorm };
    case SCE_GXM_ATTRIBUTE_FORMAT_S16N:
        return { sizes_16[idx], DkVtxAttribType_Snorm };
    case SCE_GXM_ATTRIBUTE_FORMAT_F16:
        return { sizes_16[idx], DkVtxAttribType_Float };
    case SCE_GXM_ATTRIBUTE_FORMAT_F32:
        return { sizes_32[idx], DkVtxAttribType_Float };
    case SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED:
    default:
        return { sizes_32[idx], is_signed ? DkVtxAttribType_Sint : DkVtxAttribType_Uint };
    }
}

DkBlendFactor translate_blend_factor(const SceGxmBlendFactor blend_factor) {
    switch (blend_factor) {
    case SCE_GXM_BLEND_FACTOR_ZERO:
        return DkBlendFactor_Zero;
    case SCE_GXM_BLEND_FACTOR_ONE:
        return DkBlendFactor_One;
    case SCE_GXM_BLEND_FACTOR_SRC_COLOR:
        return DkBlendFactor_SrcColor;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
        return DkBlendFactor_InvSrcColor;
    case SCE_GXM_BLEND_FACTOR_SRC_ALPHA:
        return DkBlendFactor_SrcAlpha;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
        return DkBlendFactor_InvSrcAlpha;
    case SCE_GXM_BLEND_FACTOR_DST_COLOR:
        return DkBlendFactor_DstColor;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
        return DkBlendFactor_InvDstColor;
    case SCE_GXM_BLEND_FACTOR_DST_ALPHA:
        return DkBlendFactor_DstAlpha;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
        return DkBlendFactor_InvDstAlpha;
    case SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE:
        return DkBlendFactor_SrcAlphaSaturate;
    case SCE_GXM_BLEND_FACTOR_DST_ALPHA_SATURATE:
        return DkBlendFactor_DstAlpha; // TODO Not supported.
    default:
        LOG_ERROR("Unknown blend factor: {}", fmt::underlying(blend_factor));
        return DkBlendFactor_One;
    }
}

DkBlendOp translate_blend_func(const SceGxmBlendFunc blend_func) {
    switch (blend_func) {
    case SCE_GXM_BLEND_FUNC_NONE:
    case SCE_GXM_BLEND_FUNC_ADD:
        return DkBlendOp_Add;
    case SCE_GXM_BLEND_FUNC_SUBTRACT:
        return DkBlendOp_Sub;
    case SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT:
        return DkBlendOp_RevSub;
    case SCE_GXM_BLEND_FUNC_MIN:
        return DkBlendOp_Min;
    case SCE_GXM_BLEND_FUNC_MAX:
        return DkBlendOp_Max;
    default:
        LOG_ERROR("Unknown blend func: {}", fmt::underlying(blend_func));
        return DkBlendOp_Add;
    }
}

DkPrimitive translate_primitive(SceGxmPrimitiveType primitive) {
    switch (primitive) {
    case SCE_GXM_PRIMITIVE_TRIANGLES:
        return DkPrimitive_Triangles;
    case SCE_GXM_PRIMITIVE_TRIANGLE_STRIP:
        return DkPrimitive_TriangleStrip;
    case SCE_GXM_PRIMITIVE_TRIANGLE_FAN:
        return DkPrimitive_TriangleFan;
    case SCE_GXM_PRIMITIVE_LINES:
        return DkPrimitive_Lines;
    case SCE_GXM_PRIMITIVE_POINTS:
        return DkPrimitive_Points;
    case SCE_GXM_PRIMITIVE_TRIANGLE_EDGES: // Todo: Implement this
        LOG_WARN("Unsupported primitive: SCE_GXM_PRIMITIVE_TRIANGLE_EDGES, using SCE_GXM_PRIMITIVE_TRIANGLES instead");
        return DkPrimitive_Triangles;
    default:
        LOG_ERROR("Unknown primitive: {}", fmt::underlying(primitive));
        return DkPrimitive_Triangles;
    }
}

DkCompareOp translate_depth_func(SceGxmDepthFunc depth_func) {
    switch (depth_func) {
    case SCE_GXM_DEPTH_FUNC_NEVER:
        return DkCompareOp_Never;
    case SCE_GXM_DEPTH_FUNC_LESS:
        return DkCompareOp_Less;
    case SCE_GXM_DEPTH_FUNC_EQUAL:
        return DkCompareOp_Equal;
    case SCE_GXM_DEPTH_FUNC_LESS_EQUAL:
        return DkCompareOp_Lequal;
    case SCE_GXM_DEPTH_FUNC_GREATER:
        return DkCompareOp_Greater;
    case SCE_GXM_DEPTH_FUNC_NOT_EQUAL:
        return DkCompareOp_NotEqual;
    case SCE_GXM_DEPTH_FUNC_GREATER_EQUAL:
        return DkCompareOp_Gequal;
    case SCE_GXM_DEPTH_FUNC_ALWAYS:
        return DkCompareOp_Always;
    default:
        LOG_ERROR("Unknown depth func {}", log_hex(depth_func));
        return DkCompareOp_Always;
    }
}

DkPolygonMode translate_polygon_mode(SceGxmPolygonMode polygon_mode) {
    switch (polygon_mode) {
    case SCE_GXM_POLYGON_MODE_TRIANGLE_FILL:
        return DkPolygonMode_Fill;
    case SCE_GXM_POLYGON_MODE_LINE:
    case SCE_GXM_POLYGON_MODE_TRIANGLE_LINE:
        return DkPolygonMode_Line;
    case SCE_GXM_POLYGON_MODE_POINT_10UV:
    case SCE_GXM_POLYGON_MODE_POINT:
    case SCE_GXM_POLYGON_MODE_POINT_01UV:
    case SCE_GXM_POLYGON_MODE_TRIANGLE_POINT:
        return DkPolygonMode_Point;
    default:
        LOG_ERROR("Unknown polygon mode {}", log_hex(polygon_mode));
        return DkPolygonMode_Fill;
    }
}

DkFace translate_cull_mode(SceGxmCullMode cull_mode) {
    switch (cull_mode) {
    case SCE_GXM_CULL_NONE:
        return DkFace_None;
    case SCE_GXM_CULL_CW:
        return DkFace_Front;
    case SCE_GXM_CULL_CCW:
        return DkFace_Back;
    default:
        LOG_ERROR("Unknown cull mode {}", log_hex(cull_mode));
        return DkFace_None;
    }
}

DkCompareOp translate_stencil_func(SceGxmStencilFunc stencil_func) {
    switch (stencil_func) {
    case SCE_GXM_STENCIL_FUNC_NEVER:
        return DkCompareOp_Never;
    case SCE_GXM_STENCIL_FUNC_LESS:
        return DkCompareOp_Less;
    case SCE_GXM_STENCIL_FUNC_EQUAL:
        return DkCompareOp_Equal;
    case SCE_GXM_STENCIL_FUNC_LESS_EQUAL:
        return DkCompareOp_Lequal;
    case SCE_GXM_STENCIL_FUNC_GREATER:
        return DkCompareOp_Greater;
    case SCE_GXM_STENCIL_FUNC_NOT_EQUAL:
        return DkCompareOp_NotEqual;
    case SCE_GXM_STENCIL_FUNC_GREATER_EQUAL:
        return DkCompareOp_Gequal;
    case SCE_GXM_STENCIL_FUNC_ALWAYS:
        return DkCompareOp_Always;
    default:
        LOG_ERROR("Unknown stencil func {}", log_hex(stencil_func));
        return DkCompareOp_Always;
    }
}

DkStencilOp translate_stencil_op(SceGxmStencilOp stencil_op) {
    switch (stencil_op) {
    case SCE_GXM_STENCIL_OP_KEEP:
        return DkStencilOp_Keep;
    case SCE_GXM_STENCIL_OP_ZERO:
        return DkStencilOp_Zero;
    case SCE_GXM_STENCIL_OP_REPLACE:
        return DkStencilOp_Replace;
    case SCE_GXM_STENCIL_OP_INCR:
        return DkStencilOp_Incr;
    case SCE_GXM_STENCIL_OP_DECR:
        return DkStencilOp_Decr;
    case SCE_GXM_STENCIL_OP_INVERT:
        return DkStencilOp_Invert;
    case SCE_GXM_STENCIL_OP_INCR_WRAP:
        return DkStencilOp_IncrWrap;
    case SCE_GXM_STENCIL_OP_DECR_WRAP:
        return DkStencilOp_DecrWrap;
    default:
        LOG_ERROR("Unknown stencil op {}", log_hex(stencil_op));
        return DkStencilOp_Keep;
    }
}

DkIdxFormat translate_index_format(SceGxmIndexFormat format) {
    return (format == SCE_GXM_INDEX_FORMAT_U16) ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32;
}

static constexpr DkImageSwizzle R = DkImageSwizzle_Red;
static constexpr DkImageSwizzle G = DkImageSwizzle_Green;
static constexpr DkImageSwizzle B = DkImageSwizzle_Blue;
static constexpr DkImageSwizzle A = DkImageSwizzle_Alpha;
static constexpr DkImageSwizzle S0 = DkImageSwizzle_Zero;
static constexpr DkImageSwizzle S1 = DkImageSwizzle_One;

static constexpr Swizzle swizzle_identity = rgba_mapping;

// SceGxmSwizzle1Mode
static constexpr Swizzle swizzle_r001 = { R, S0, S0, S1 };
static constexpr Swizzle swizzle_r000 = { R, S0, S0, S0 };
static constexpr Swizzle swizzle_r111 = { R, S1, S1, S1 };
static constexpr Swizzle swizzle_rrrr = { R, R, R, R };
static constexpr Swizzle swizzle_rrr0 = { R, R, R, S0 };
static constexpr Swizzle swizzle_rrr1 = { R, R, R, S1 };
static constexpr Swizzle swizzle_000r = { S0, S0, S0, R };
static constexpr Swizzle swizzle_111r = { S1, S1, S1, R };

// SceGxmSwizzle2Mode
static constexpr Swizzle swizzle_rg01 = { R, G, S0, S1 };
static constexpr Swizzle swizzle_gr01 = { G, R, S0, S1 };
static constexpr Swizzle swizzle_rg00 = { R, G, S0, S0 };
static constexpr Swizzle swizzle_rrrg = { R, R, R, G };
static constexpr Swizzle swizzle_gggr = { G, G, G, R };
static constexpr Swizzle swizzle_rgrg = { R, G, R, G };
static constexpr Swizzle swizzle_gr00 = { G, R, S0, S0 };

// SceGxmSwizzle3Mode
static constexpr Swizzle swizzle_bgr1 = { B, G, R, S1 };
static constexpr Swizzle swizzle_rgb1 = { R, G, B, S1 };

// SceGxmSwizzle4Mode
static constexpr Swizzle swizzle_rgba = { R, G, B, A };
static constexpr Swizzle swizzle_bgra = { B, G, R, A };
static constexpr Swizzle swizzle_abgr = { A, B, G, R };
static constexpr Swizzle swizzle_gbar = { G, B, A, R };
static constexpr Swizzle swizzle_abg1 = { A, B, G, S1 };
static constexpr Swizzle swizzle_gba1 = { G, B, A, S1 };

// U4U4U4U4 is R4G4B4A4 in the Vulkan renderer, with R in the high bits. RGBA4_Unorm has it in the low ones.
static constexpr Swizzle channels_r4g4b4a4_to_rgba4 = { A, B, G, R };

namespace color {

static Swizzle translate_swizzle2(SceGxmColorSwizzle2Mode mode) {
    switch (mode) {
    case SCE_GXM_COLOR_SWIZZLE2_GR:
        return swizzle_rg01;
    case SCE_GXM_COLOR_SWIZZLE2_RG:
        return swizzle_gr01;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

static Swizzle translate_swizzle3(SceGxmColorSwizzle3Mode mode) {
    switch (mode) {
    case SCE_GXM_COLOR_SWIZZLE3_BGR:
        return swizzle_rgb1;
    case SCE_GXM_COLOR_SWIZZLE3_RGB:
        return swizzle_bgr1;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

// Convert the swizzle when the format has a BGR (or RGB packed) layout
static Swizzle translate_swizzle3_bgr(SceGxmColorSwizzle3Mode mode) {
    switch (mode) {
    case SCE_GXM_COLOR_SWIZZLE3_BGR:
        return swizzle_bgr1;
    case SCE_GXM_COLOR_SWIZZLE3_RGB:
        return swizzle_rgb1;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

static Swizzle translate_swizzle4(SceGxmColorSwizzle4Mode mode) {
    switch (mode) {
    case SCE_GXM_COLOR_SWIZZLE4_ABGR:
        return swizzle_rgba;
    case SCE_GXM_COLOR_SWIZZLE4_ARGB:
        return swizzle_bgra;
    case SCE_GXM_COLOR_SWIZZLE4_RGBA:
        return swizzle_abgr;
    case SCE_GXM_COLOR_SWIZZLE4_BGRA:
        return swizzle_gbar;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

// Convert the swizzle when the format has a ABGR (or RGBA packed) layout
static Swizzle translate_swizzle4_abgr(SceGxmColorSwizzle4Mode mode) {
    switch (mode) {
    case SCE_GXM_COLOR_SWIZZLE4_ABGR:
        return swizzle_abgr;
    case SCE_GXM_COLOR_SWIZZLE4_ARGB:
        return swizzle_gbar;
    case SCE_GXM_COLOR_SWIZZLE4_RGBA:
        return swizzle_rgba;
    case SCE_GXM_COLOR_SWIZZLE4_BGRA:
        return swizzle_bgra;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

// U1U5U5U5 is stored as BGR5A1_Unorm (A in bit 15, R in bits 10-14, B in bits 0-4).
// GXM names the fields from the most significant bit: ABGR is A1B5G5R5 and ARGB is A1R5G5B5.
// RGBA/BGRA (U5U5U5U1) match ARGB/ABGR once their 1-bit field is moved to bit 15, which
// is how their textures are uploaded (see texture::translate_swizzle).
static Swizzle translate_swizzle4_a1r5g5b5(SceGxmColorSwizzle4Mode mode) {
    switch (mode) {
    case SCE_GXM_COLOR_SWIZZLE4_ABGR:
    case SCE_GXM_COLOR_SWIZZLE4_BGRA:
        return swizzle_bgra;
    case SCE_GXM_COLOR_SWIZZLE4_ARGB:
    case SCE_GXM_COLOR_SWIZZLE4_RGBA:
        return swizzle_rgba;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

Swizzle translate_swizzle(SceGxmColorFormat format) {
    // The image has more components than the format, see get_image_format()
    switch (format) {
    case SCE_GXM_COLOR_FORMAT_U8_A:
    case SCE_GXM_COLOR_FORMAT_S8_A:
        return swizzle_000r;
    case SCE_GXM_COLOR_FORMAT_U16_G:
    case SCE_GXM_COLOR_FORMAT_S16_G:
    case SCE_GXM_COLOR_FORMAT_F16_G:
        return { S0, R, S0, S1 };
    case SCE_GXM_COLOR_FORMAT_U8U8_RA:
    case SCE_GXM_COLOR_FORMAT_S8S8_RA:
        return { G, S0, S0, R };
    case SCE_GXM_COLOR_FORMAT_U8U8_AR:
    case SCE_GXM_COLOR_FORMAT_S8S8_AR:
        return { R, S0, S0, G };
    default:
        break;
    }

    const SceGxmColorBaseFormat base_format = gxm::get_base_format(format);
    const uint32_t swizzle = format & SCE_GXM_COLOR_SWIZZLE_MASK;
    switch (base_format) {
    case SCE_GXM_COLOR_BASE_FORMAT_U8:
    case SCE_GXM_COLOR_BASE_FORMAT_S8:
    case SCE_GXM_COLOR_BASE_FORMAT_U16:
    case SCE_GXM_COLOR_BASE_FORMAT_S16:
    case SCE_GXM_COLOR_BASE_FORMAT_F16:
    case SCE_GXM_COLOR_BASE_FORMAT_F32:
        return swizzle_r001;

    case SCE_GXM_COLOR_BASE_FORMAT_U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_S8S8:
    case SCE_GXM_COLOR_BASE_FORMAT_U16U16:
    case SCE_GXM_COLOR_BASE_FORMAT_S16S16:
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16:
    case SCE_GXM_COLOR_BASE_FORMAT_F32F32:
        return translate_swizzle2(static_cast<SceGxmColorSwizzle2Mode>(swizzle));

    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9:
        return translate_swizzle3(static_cast<SceGxmColorSwizzle3Mode>(swizzle));

    // Red is always in the lowest bits of the image
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10:
        return translate_swizzle3(SCE_GXM_COLOR_SWIZZLE3_BGR);

    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
        return translate_swizzle3_bgr(static_cast<SceGxmColorSwizzle3Mode>(swizzle));

    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_COLOR_BASE_FORMAT_S8S8S8S8:
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16:
    case SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2:
    case SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10:
        return translate_swizzle4(static_cast<SceGxmColorSwizzle4Mode>(swizzle));

    // The alpha is always in the highest bits of the image
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10:
        return translate_swizzle4(with_high_alpha(static_cast<SceGxmColorSwizzle4Mode>(swizzle)));

    // the surface is RGBA8, it is packed to memory in the order of RGBA4_Unorm
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4:
        return remap_channels(translate_swizzle4_abgr(static_cast<SceGxmColorSwizzle4Mode>(swizzle)), channels_r4g4b4a4_to_rgba4);

    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5:
        return translate_swizzle4_a1r5g5b5(static_cast<SceGxmColorSwizzle4Mode>(swizzle));

    default:
        LOG_ERROR("Unknown format {}", log_hex(base_format));
        return swizzle_identity;
    }
}

DkImageFormat translate_surface_format(SceGxmColorFormat format) {
    const SceGxmColorBaseFormat base_format = get_image_format(format);
    switch (base_format) {
    // classic unpacked formats
    case SCE_GXM_COLOR_BASE_FORMAT_U8:
        return DkImageFormat_R8_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_S8:
        return DkImageFormat_R8_Snorm;
    case SCE_GXM_COLOR_BASE_FORMAT_U16:
        return DkImageFormat_R16_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_S16:
        return DkImageFormat_R16_Snorm;
    case SCE_GXM_COLOR_BASE_FORMAT_F16:
        return DkImageFormat_R16_Float;
    case SCE_GXM_COLOR_BASE_FORMAT_F32:
        return DkImageFormat_R32_Float;

    case SCE_GXM_COLOR_BASE_FORMAT_U8U8:
        return DkImageFormat_RG8_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_S8S8:
        return DkImageFormat_RG8_Snorm;
    case SCE_GXM_COLOR_BASE_FORMAT_U16U16:
        return DkImageFormat_RG16_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_S16S16:
        return DkImageFormat_RG16_Snorm;
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16:
        return DkImageFormat_RG16_Float;
    case SCE_GXM_COLOR_BASE_FORMAT_F32F32:
        return DkImageFormat_RG32_Float;

    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8:
        return DkImageFormat_RGBA8_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_S8S8S8S8:
        return DkImageFormat_RGBA8_Snorm;
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16:
        return DkImageFormat_RGBA16_Float;

    // packed formats
    case SCE_GXM_COLOR_BASE_FORMAT_U5U6U5:
        // R in the high bits, like R5G6B5
        return DkImageFormat_BGR565_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10:
        return DkImageFormat_RG11B10_Float;
    case SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9:
        return DkImageFormat_RGBA16_Float;
    case SCE_GXM_COLOR_BASE_FORMAT_U8U8U8:
        // 24 bit packed RGB is not renderable, use rgba8 instead
        return DkImageFormat_RGBA8_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_U8U3U3U2:
        return DkImageFormat_RGBA8_Unorm;

    case SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5:
        // A in bit 15 and R in bits 10-14, like A1R5G5B5
        return DkImageFormat_BGR5A1_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4:
        // RGBA4_Unorm is not renderable
        return DkImageFormat_RGBA8_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10:
        return DkImageFormat_RGB10A2_Unorm;
    case SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10:
        // This format is not supported on modern GPUs, give something bigger
        return DkImageFormat_RGBA16_Float;

    default:
        LOG_ERROR("Unknown format {}", log_hex(base_format));
        return DkImageFormat_None;
    }
}
} // namespace color

namespace texture {

static Swizzle translate_swizzle1(SceGxmTextureSwizzle1Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE1_R:
        return swizzle_r001;
    case SCE_GXM_TEXTURE_SWIZZLE1_000R:
        return swizzle_r000;
    case SCE_GXM_TEXTURE_SWIZZLE1_111R:
        return swizzle_r111;
    case SCE_GXM_TEXTURE_SWIZZLE1_RRRR:
        return swizzle_rrrr;
    case SCE_GXM_TEXTURE_SWIZZLE1_0RRR:
        return swizzle_rrr0;
    case SCE_GXM_TEXTURE_SWIZZLE1_1RRR:
        return swizzle_rrr1;
    case SCE_GXM_TEXTURE_SWIZZLE1_R000:
        return swizzle_000r;
    case SCE_GXM_TEXTURE_SWIZZLE1_R111:
        return swizzle_111r;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

static Swizzle translate_swizzle2(SceGxmTextureSwizzle2Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE2_GR:
        return swizzle_rg01;
    case SCE_GXM_TEXTURE_SWIZZLE2_00GR:
        return swizzle_rg00;
    case SCE_GXM_TEXTURE_SWIZZLE2_GRRR:
        return swizzle_rrrg;
    case SCE_GXM_TEXTURE_SWIZZLE2_RGGG:
        return swizzle_gggr;
    case SCE_GXM_TEXTURE_SWIZZLE2_GRGR:
        return swizzle_rgrg;
    case SCE_GXM_TEXTURE_SWIZZLE2_00RG:
        return swizzle_gr00;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

static Swizzle translate_swizzleds(SceGxmTextureSwizzle2ModeAlt mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE2_SD:
        return swizzle_identity;
    case SCE_GXM_TEXTURE_SWIZZLE2_DS:
        return swizzle_identity;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

static Swizzle translate_swizzle3(SceGxmTextureSwizzle3Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE3_BGR:
        return swizzle_rgb1;
    case SCE_GXM_TEXTURE_SWIZZLE3_RGB:
        return swizzle_bgr1;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

// Convert the swizzle when the format has a BGR (or RGB packed) layout
static Swizzle translate_swizzle3_bgr(SceGxmTextureSwizzle3Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE3_BGR:
        return swizzle_bgr1;
    case SCE_GXM_TEXTURE_SWIZZLE3_RGB:
        return swizzle_rgb1;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

static Swizzle translate_swizzle4(SceGxmTextureSwizzle4Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE4_ABGR:
        return swizzle_rgba;
    case SCE_GXM_TEXTURE_SWIZZLE4_ARGB:
        return swizzle_bgra;
    case SCE_GXM_TEXTURE_SWIZZLE4_RGBA:
        return swizzle_abgr;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGRA:
        return swizzle_gbar;
    case SCE_GXM_TEXTURE_SWIZZLE4_1BGR:
        return swizzle_rgb1;
    case SCE_GXM_TEXTURE_SWIZZLE4_1RGB:
        return swizzle_bgr1;
    case SCE_GXM_TEXTURE_SWIZZLE4_RGB1:
        return swizzle_abg1;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGR1:
        return swizzle_gba1;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

// Convert the swizzle when the format has a ABGR (or RGBA packed) layout
static Swizzle translate_swizzle4_abgr(SceGxmTextureSwizzle4Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE4_ABGR:
        return swizzle_abgr;
    case SCE_GXM_TEXTURE_SWIZZLE4_ARGB:
        return swizzle_gbar;
    case SCE_GXM_TEXTURE_SWIZZLE4_RGBA:
        return swizzle_rgba;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGRA:
        return swizzle_bgra;
    case SCE_GXM_TEXTURE_SWIZZLE4_1BGR:
        return swizzle_abg1;
    case SCE_GXM_TEXTURE_SWIZZLE4_1RGB:
        return swizzle_gba1;
    case SCE_GXM_TEXTURE_SWIZZLE4_RGB1:
        return swizzle_rgb1;
    case SCE_GXM_TEXTURE_SWIZZLE4_BGR1:
        return swizzle_bgr1;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

// U1U5U5U5 is uploaded as BGR5A1_Unorm (A in bit 15, R in bits 10-14, B in bits 0-4).
// GXM names the fields from the most significant bit: ABGR is A1B5G5R5 and ARGB is A1R5G5B5.
// The U5U5U5U1/U5U5U5X1 variants (RGBA, BGRA, RGB1, BGR1) keep their 1-bit field in bit 0;
// the upload moves it to bit 15, which turns them into ARGB, ABGR, 1RGB and 1BGR.
static Swizzle translate_swizzle4_a1r5g5b5(SceGxmTextureSwizzle4Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE4_ABGR:
    case SCE_GXM_TEXTURE_SWIZZLE4_BGRA:
        return swizzle_bgra;
    case SCE_GXM_TEXTURE_SWIZZLE4_ARGB:
    case SCE_GXM_TEXTURE_SWIZZLE4_RGBA:
        return swizzle_rgba;
    case SCE_GXM_TEXTURE_SWIZZLE4_1BGR:
    case SCE_GXM_TEXTURE_SWIZZLE4_BGR1:
        return swizzle_bgr1;
    case SCE_GXM_TEXTURE_SWIZZLE4_1RGB:
    case SCE_GXM_TEXTURE_SWIZZLE4_RGB1:
        return swizzle_rgb1;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

static Swizzle translate_swizzleyuv420(SceGxmTextureSwizzleYUV420Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE_YUV_CSC0:
    case SCE_GXM_TEXTURE_SWIZZLE_YVU_CSC0:
    case SCE_GXM_TEXTURE_SWIZZLE_YUV_CSC1:
    case SCE_GXM_TEXTURE_SWIZZLE_YVU_CSC1:
        return swizzle_identity;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

static Swizzle translate_swizzleyuv422(SceGxmTextureSwizzleYUV422Mode mode) {
    switch (mode) {
    case SCE_GXM_TEXTURE_SWIZZLE_YUYV_CSC0:
    case SCE_GXM_TEXTURE_SWIZZLE_YVYU_CSC0:
    case SCE_GXM_TEXTURE_SWIZZLE_UYVY_CSC0:
    case SCE_GXM_TEXTURE_SWIZZLE_VYUY_CSC0:
    case SCE_GXM_TEXTURE_SWIZZLE_YUYV_CSC1:
    case SCE_GXM_TEXTURE_SWIZZLE_YVYU_CSC1:
    case SCE_GXM_TEXTURE_SWIZZLE_UYVY_CSC1:
    case SCE_GXM_TEXTURE_SWIZZLE_VYUY_CSC1:
        return swizzle_identity;
    default:
        LOG_ERROR("Unknown swizzle mode {}", log_hex(mode));
        return swizzle_identity;
    }
}

Swizzle translate_swizzle(SceGxmTextureFormat format) {
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    const uint32_t swizzle = format & SCE_GXM_TEXTURE_SWIZZLE_MASK;
    switch (base_format) {
    // 1 Component.
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
        return translate_swizzle1(static_cast<SceGxmTextureSwizzle1Mode>(swizzle));

    // 2 components
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
        return translate_swizzle2(static_cast<SceGxmTextureSwizzle2Mode>(swizzle));

    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
        return translate_swizzleds(static_cast<SceGxmTextureSwizzle2ModeAlt>(swizzle));

    // 3 components
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9:
    case SCE_GXM_TEXTURE_BASE_FORMAT_ETC1:
        return translate_swizzle3(static_cast<SceGxmTextureSwizzle3Mode>(swizzle));

    // Red is always in the lowest bits of the image
    case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10:
        return translate_swizzle3(SCE_GXM_TEXTURE_SWIZZLE3_BGR);

    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5:
        return translate_swizzle3_bgr(static_cast<SceGxmTextureSwizzle3Mode>(swizzle));

    // 4 components
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
        return translate_swizzle4(static_cast<SceGxmTextureSwizzle4Mode>(swizzle));

    // The alpha is always in the highest bits of the image
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10:
        return translate_swizzle4(renderer::texture::with_high_alpha(static_cast<SceGxmTextureSwizzle4Mode>(swizzle)));

    // uploaded with the bytes of R4G4B4A4, read through RGBA4_Unorm
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4:
        return remap_channels(translate_swizzle4_abgr(static_cast<SceGxmTextureSwizzle4Mode>(swizzle)), channels_r4g4b4a4_to_rgba4);

    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
        return translate_swizzle4_a1r5g5b5(static_cast<SceGxmTextureSwizzle4Mode>(swizzle));

    // YUV420.
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3:
        return translate_swizzleyuv420(static_cast<SceGxmTextureSwizzleYUV420Mode>(swizzle));

    // YUV422
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV422:
        return translate_swizzleyuv422(static_cast<SceGxmTextureSwizzleYUV422Mode>(swizzle));

    default:
        LOG_ERROR("Unknown format {}", log_hex(base_format));
        return swizzle_identity;
    }
}

DkImageFormat translate_format(SceGxmTextureBaseFormat base_format) {
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
        return DkImageFormat_R8_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
        return DkImageFormat_R8_Snorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
        return DkImageFormat_R16_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16:
        return DkImageFormat_R16_Snorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16:
        return DkImageFormat_R16_Float;
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
    // Shaders sample 32 bit integers as the floats with the same bits
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S32:
        return DkImageFormat_R32_Float;

    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
        return DkImageFormat_RG8_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8:
        return DkImageFormat_RG8_Snorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16:
        return DkImageFormat_RG16_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16:
        return DkImageFormat_RG16_Snorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16:
        return DkImageFormat_RG16_Float;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32:
        return DkImageFormat_RG32_Float;

    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
        return DkImageFormat_RGBA8_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8:
        return DkImageFormat_RGBA8_Snorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16U16U16:
        return DkImageFormat_RGBA16_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16S16S16:
        return DkImageFormat_RGBA16_Snorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16:
        return DkImageFormat_RGBA16_Float;

    case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5:
        // R in bits 11-15, like R5G6B5
        return DkImageFormat_BGR565_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10:
        return DkImageFormat_RG11B10_Float;
    case SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9:
        return DkImageFormat_E5BGR9_Float;

    // the following formats are all decompressed to u8u8u8u8
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3:
    case SCE_GXM_TEXTURE_BASE_FORMAT_YUV422:
        return DkImageFormat_RGBA8_Unorm;

    // Because of the lack of support of s8s8s8, an alpha channel is added to this texture
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8:
        return DkImageFormat_RGBA8_Snorm;

    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4:
        // nibbles in the reverse order of R4G4B4A4, see translate_swizzle
        return DkImageFormat_RGBA4_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5:
        // U5U5U5U1 variants are converted on upload, see translate_swizzle4_a1r5g5b5
        return DkImageFormat_BGR5A1_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10:
        return DkImageFormat_RGB10A2_Unorm;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10:
        // not supported by modern GPUs
        return DkImageFormat_RGBA16_Float;

    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
        return DkImageFormat_RGBA_BC1;

    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
        return DkImageFormat_RGBA_BC2;

    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
        return DkImageFormat_RGBA_BC3;

    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
        return DkImageFormat_R_BC4_Unorm;

    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
        return DkImageFormat_R_BC4_Snorm;

    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
        return DkImageFormat_RG_BC5_Unorm;

    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
        return DkImageFormat_RG_BC5_Snorm;

    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC6H:
        return DkImageFormat_RGBA_BC6H_UF16_Float;

    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC6H:
        return DkImageFormat_RGBA_BC6H_SF16_Float;

    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC7:
        return DkImageFormat_RGBA_BC7_Unorm;

    case SCE_GXM_TEXTURE_BASE_FORMAT_ETC1:
        return DkImageFormat_RGB_ETC2;

#define ASTC_FMT(b_x, b_y)                              \
    case SCE_GXM_TEXTURE_BASE_FORMAT_ASTC##b_x##x##b_y: \
        return DkImageFormat_RGBA_ASTC_##b_x##x##b_y;

#include "../texture/astc_formats.inc"
#undef ASTC_FMT

    default:
        LOG_ERROR("Unknown format {}", log_hex(base_format));
        return DkImageFormat_None;
    }
}

DkWrapMode translate_address_mode(SceGxmTextureAddrMode src) {
    switch (src) {
    case SCE_GXM_TEXTURE_ADDR_REPEAT:
        return DkWrapMode_Repeat;
    case SCE_GXM_TEXTURE_ADDR_MIRROR:
        return DkWrapMode_MirroredRepeat;
    case SCE_GXM_TEXTURE_ADDR_CLAMP:
        return DkWrapMode_ClampToEdge;
    case SCE_GXM_TEXTURE_ADDR_MIRROR_CLAMP:
        return DkWrapMode_MirrorClampToEdge;
    case SCE_GXM_TEXTURE_ADDR_REPEAT_IGNORE_BORDER:
    case SCE_GXM_TEXTURE_ADDR_CLAMP_FULL_BORDER:
    case SCE_GXM_TEXTURE_ADDR_CLAMP_IGNORE_BORDER:
    case SCE_GXM_TEXTURE_ADDR_CLAMP_HALF_BORDER:
        LOG_ERROR_ONCE("Unhandled border color address mode, texture will be corrupted. Please report it to the developers.");
        return (src == SCE_GXM_TEXTURE_ADDR_REPEAT_IGNORE_BORDER) ? DkWrapMode_Repeat : DkWrapMode_ClampToBorder;
    default:
        LOG_ERROR("Unknown address mode {}", log_hex(src));
        return DkWrapMode_ClampToEdge;
    }
}

DkFilter translate_filter(SceGxmTextureFilter src) {
    switch (src) {
    case SCE_GXM_TEXTURE_FILTER_POINT:
    case SCE_GXM_TEXTURE_FILTER_MIPMAP_POINT:
        return DkFilter_Nearest;
    case SCE_GXM_TEXTURE_FILTER_LINEAR:
    case SCE_GXM_TEXTURE_FILTER_MIPMAP_LINEAR:
        return DkFilter_Linear;
    default:
        LOG_ERROR("Unknown texture filter {}", log_hex(src));
        return DkFilter_Nearest;
    }
}

DkMipFilter translate_mip_filter(bool mip_filter) {
    // as the Vulkan sampler does
    return mip_filter ? DkMipFilter_Linear : DkMipFilter_Nearest;
}
} // namespace texture

namespace {
struct FormatInfo {
    uint8_t bytes; // per pixel, or per block when compressed
    uint8_t block_height;
    uint8_t components;
    uint8_t first_bits;
};
} // namespace

static FormatInfo get_format_info(DkImageFormat format) {
    switch (format) {
    case DkImageFormat_R8_Unorm:
    case DkImageFormat_R8_Snorm:
    case DkImageFormat_R8_Uint:
    case DkImageFormat_R8_Sint:
    case DkImageFormat_S8:
        return { 1, 1, 1, 8 };
    case DkImageFormat_R16_Float:
    case DkImageFormat_R16_Unorm:
    case DkImageFormat_R16_Snorm:
    case DkImageFormat_R16_Uint:
    case DkImageFormat_R16_Sint:
    case DkImageFormat_Z16:
        return { 2, 1, 1, 16 };
    case DkImageFormat_R32_Float:
    case DkImageFormat_R32_Uint:
    case DkImageFormat_R32_Sint:
    case DkImageFormat_ZF32:
        return { 4, 1, 1, 32 };
    case DkImageFormat_RG8_Unorm:
    case DkImageFormat_RG8_Snorm:
    case DkImageFormat_RG8_Uint:
    case DkImageFormat_RG8_Sint:
        return { 2, 1, 2, 8 };
    case DkImageFormat_RG16_Float:
    case DkImageFormat_RG16_Unorm:
    case DkImageFormat_RG16_Snorm:
    case DkImageFormat_RG16_Uint:
    case DkImageFormat_RG16_Sint:
        return { 4, 1, 2, 16 };
    case DkImageFormat_RG32_Float:
    case DkImageFormat_RG32_Uint:
    case DkImageFormat_RG32_Sint:
        return { 8, 1, 2, 32 };
    case DkImageFormat_RGB32_Float:
    case DkImageFormat_RGB32_Uint:
    case DkImageFormat_RGB32_Sint:
        return { 12, 1, 3, 32 };
    case DkImageFormat_RGBA8_Unorm:
    case DkImageFormat_RGBA8_Snorm:
    case DkImageFormat_RGBA8_Uint:
    case DkImageFormat_RGBA8_Sint:
    case DkImageFormat_RGBA8_Unorm_sRGB:
    case DkImageFormat_BGRA8_Unorm:
    case DkImageFormat_BGRA8_Unorm_sRGB:
        return { 4, 1, 4, 8 };
    case DkImageFormat_RGBX8_Unorm:
    case DkImageFormat_RGBX8_Snorm:
    case DkImageFormat_RGBX8_Uint:
    case DkImageFormat_RGBX8_Sint:
    case DkImageFormat_RGBX8_Unorm_sRGB:
    case DkImageFormat_BGRX8_Unorm:
    case DkImageFormat_BGRX8_Unorm_sRGB:
        return { 4, 1, 3, 8 };
    case DkImageFormat_RGBA16_Float:
    case DkImageFormat_RGBA16_Unorm:
    case DkImageFormat_RGBA16_Snorm:
    case DkImageFormat_RGBA16_Uint:
    case DkImageFormat_RGBA16_Sint:
        return { 8, 1, 4, 16 };
    case DkImageFormat_RGBX16_Float:
    case DkImageFormat_RGBX16_Unorm:
    case DkImageFormat_RGBX16_Snorm:
    case DkImageFormat_RGBX16_Uint:
    case DkImageFormat_RGBX16_Sint:
        return { 8, 1, 3, 16 };
    case DkImageFormat_RGBA32_Float:
    case DkImageFormat_RGBA32_Uint:
    case DkImageFormat_RGBA32_Sint:
        return { 16, 1, 4, 32 };
    case DkImageFormat_RGBX32_Float:
    case DkImageFormat_RGBX32_Uint:
    case DkImageFormat_RGBX32_Sint:
        return { 16, 1, 3, 32 };
    case DkImageFormat_Z24X8:
        return { 4, 1, 1, 24 };
    case DkImageFormat_Z24S8:
        return { 4, 1, 2, 24 };
    case DkImageFormat_ZF32_X24S8:
        return { 8, 1, 2, 32 };
    case DkImageFormat_RGBA4_Unorm:
        return { 2, 1, 4, 4 };
    case DkImageFormat_RGB5_Unorm:
    case DkImageFormat_RGB565_Unorm:
    case DkImageFormat_BGR565_Unorm:
    case DkImageFormat_BGR5_Unorm:
        return { 2, 1, 3, 5 };
    case DkImageFormat_RGB5A1_Unorm:
    // deko3d and drako3d spell A1BGR5 differently, it is never used
    case DkImageFormat_BGR5A1_Unorm:
        return { 2, 1, 4, 5 };
    case DkImageFormat_RGB10A2_Unorm:
    case DkImageFormat_RGB10A2_Uint:
        return { 4, 1, 4, 10 };
    case DkImageFormat_RG11B10_Float:
        return { 4, 1, 3, 11 };
    case DkImageFormat_E5BGR9_Float:
        return { 4, 1, 3, 9 };

    // compressed formats give the bits of their decoded components
    case DkImageFormat_RGB_BC1:
    case DkImageFormat_RGB_BC1_sRGB:
    case DkImageFormat_RGB_ETC2:
    case DkImageFormat_RGB_ETC2_sRGB:
        return { 8, 4, 3, 8 };
    case DkImageFormat_RGBA_BC1:
    case DkImageFormat_RGBA_BC1_sRGB:
    case DkImageFormat_RGB_PTA_ETC2:
    case DkImageFormat_RGB_PTA_ETC2_sRGB:
        return { 8, 4, 4, 8 };
    case DkImageFormat_RGBA_BC2:
    case DkImageFormat_RGBA_BC2_sRGB:
    case DkImageFormat_RGBA_BC3:
    case DkImageFormat_RGBA_BC3_sRGB:
    case DkImageFormat_RGBA_BC7_Unorm:
    case DkImageFormat_RGBA_BC7_Unorm_sRGB:
    case DkImageFormat_RGBA_ETC2:
    case DkImageFormat_RGBA_ETC2_sRGB:
        return { 16, 4, 4, 8 };
    case DkImageFormat_R_BC4_Unorm:
    case DkImageFormat_R_BC4_Snorm:
    case DkImageFormat_R_ETC2_Unorm:
    case DkImageFormat_R_ETC2_Snorm:
        return { 8, 4, 1, 8 };
    case DkImageFormat_RG_BC5_Unorm:
    case DkImageFormat_RG_BC5_Snorm:
    case DkImageFormat_RG_ETC2_Unorm:
    case DkImageFormat_RG_ETC2_Snorm:
        return { 16, 4, 2, 8 };
    case DkImageFormat_RGBA_BC6H_SF16_Float:
    case DkImageFormat_RGBA_BC6H_UF16_Float:
        return { 16, 4, 3, 16 };

#define ASTC_INFO(b_x, b_y)                            \
    case DkImageFormat_RGBA_ASTC_##b_x##x##b_y:        \
    case DkImageFormat_RGBA_ASTC_##b_x##x##b_y##_sRGB: \
        return { 16, b_y, 4, 8 };
        ASTC_INFO(4, 4)
        ASTC_INFO(5, 4)
        ASTC_INFO(5, 5)
        ASTC_INFO(6, 5)
        ASTC_INFO(6, 6)
        ASTC_INFO(8, 5)
        ASTC_INFO(8, 6)
        ASTC_INFO(8, 8)
        ASTC_INFO(10, 5)
        ASTC_INFO(10, 6)
        ASTC_INFO(10, 8)
        ASTC_INFO(10, 10)
        ASTC_INFO(12, 10)
        ASTC_INFO(12, 12)
#undef ASTC_INFO

    default:
        LOG_ERROR("Unknown deko3d format {}", fmt::underlying(format));
        return { 4, 1, 4, 8 };
    }
}

uint32_t get_bytes_per_block(DkImageFormat format) {
    return get_format_info(format).bytes;
}

uint32_t get_block_height(DkImageFormat format) {
    return get_format_info(format).block_height;
}

uint32_t get_component_count(DkImageFormat format) {
    return get_format_info(format).components;
}

uint32_t get_first_component_bits(DkImageFormat format) {
    return get_format_info(format).first_bits;
}

namespace {
struct SrgbPair {
    DkImageFormat linear;
    DkImageFormat srgb;
};
} // namespace

static constexpr SrgbPair srgb_pairs[] = {
    { DkImageFormat_RGBA8_Unorm, DkImageFormat_RGBA8_Unorm_sRGB },
    { DkImageFormat_RGBX8_Unorm, DkImageFormat_RGBX8_Unorm_sRGB },
    { DkImageFormat_BGRA8_Unorm, DkImageFormat_BGRA8_Unorm_sRGB },
    { DkImageFormat_BGRX8_Unorm, DkImageFormat_BGRX8_Unorm_sRGB },
    { DkImageFormat_RGB_BC1, DkImageFormat_RGB_BC1_sRGB },
    { DkImageFormat_RGBA_BC1, DkImageFormat_RGBA_BC1_sRGB },
    { DkImageFormat_RGBA_BC2, DkImageFormat_RGBA_BC2_sRGB },
    { DkImageFormat_RGBA_BC3, DkImageFormat_RGBA_BC3_sRGB },
    { DkImageFormat_RGBA_BC7_Unorm, DkImageFormat_RGBA_BC7_Unorm_sRGB },
    { DkImageFormat_RGB_ETC2, DkImageFormat_RGB_ETC2_sRGB },
    { DkImageFormat_RGB_PTA_ETC2, DkImageFormat_RGB_PTA_ETC2_sRGB },
    { DkImageFormat_RGBA_ETC2, DkImageFormat_RGBA_ETC2_sRGB },
    { DkImageFormat_RGBA_ASTC_4x4, DkImageFormat_RGBA_ASTC_4x4_sRGB },
    { DkImageFormat_RGBA_ASTC_5x4, DkImageFormat_RGBA_ASTC_5x4_sRGB },
    { DkImageFormat_RGBA_ASTC_5x5, DkImageFormat_RGBA_ASTC_5x5_sRGB },
    { DkImageFormat_RGBA_ASTC_6x5, DkImageFormat_RGBA_ASTC_6x5_sRGB },
    { DkImageFormat_RGBA_ASTC_6x6, DkImageFormat_RGBA_ASTC_6x6_sRGB },
    { DkImageFormat_RGBA_ASTC_8x5, DkImageFormat_RGBA_ASTC_8x5_sRGB },
    { DkImageFormat_RGBA_ASTC_8x6, DkImageFormat_RGBA_ASTC_8x6_sRGB },
    { DkImageFormat_RGBA_ASTC_8x8, DkImageFormat_RGBA_ASTC_8x8_sRGB },
    { DkImageFormat_RGBA_ASTC_10x5, DkImageFormat_RGBA_ASTC_10x5_sRGB },
    { DkImageFormat_RGBA_ASTC_10x6, DkImageFormat_RGBA_ASTC_10x6_sRGB },
    { DkImageFormat_RGBA_ASTC_10x8, DkImageFormat_RGBA_ASTC_10x8_sRGB },
    { DkImageFormat_RGBA_ASTC_10x10, DkImageFormat_RGBA_ASTC_10x10_sRGB },
    { DkImageFormat_RGBA_ASTC_12x10, DkImageFormat_RGBA_ASTC_12x10_sRGB },
    { DkImageFormat_RGBA_ASTC_12x12, DkImageFormat_RGBA_ASTC_12x12_sRGB },
};

DkImageFormat linear_to_srgb(DkImageFormat format) {
    for (const SrgbPair &pair : srgb_pairs) {
        if (pair.linear == format)
            return pair.srgb;
    }
    return format;
}

DkImageFormat srgb_to_linear(DkImageFormat format) {
    for (const SrgbPair &pair : srgb_pairs) {
        if (pair.srgb == format)
            return pair.linear;
    }
    return format;
}

bool is_integer_format(DkImageFormat format) {
    switch (format) {
    case DkImageFormat_R8_Uint:
    case DkImageFormat_R8_Sint:
    case DkImageFormat_R16_Uint:
    case DkImageFormat_R16_Sint:
    case DkImageFormat_R32_Uint:
    case DkImageFormat_R32_Sint:
    case DkImageFormat_RG8_Uint:
    case DkImageFormat_RG8_Sint:
    case DkImageFormat_RG16_Uint:
    case DkImageFormat_RG16_Sint:
    case DkImageFormat_RG32_Uint:
    case DkImageFormat_RG32_Sint:
    case DkImageFormat_RGBA8_Uint:
    case DkImageFormat_RGBA8_Sint:
    case DkImageFormat_RGBA16_Uint:
    case DkImageFormat_RGBA16_Sint:
    case DkImageFormat_RGBA32_Uint:
    case DkImageFormat_RGBA32_Sint:
        return true;
    default:
        return false;
    }
}

bool is_non_filterable_float_format(DkImageFormat format) {
    // SGX543 does not support hardware linear filtering on 32-bit float color formats.
    switch (format) {
    case DkImageFormat_R32_Float:
    case DkImageFormat_RG32_Float:
    case DkImageFormat_RGBA32_Float:
        return true;
    default:
        return false;
    }
}

bool can_render(DkImageFormat format) {
    switch (format) {
    case DkImageFormat_R8_Unorm:
    case DkImageFormat_R8_Snorm:
    case DkImageFormat_R8_Uint:
    case DkImageFormat_R8_Sint:
    case DkImageFormat_R16_Float:
    case DkImageFormat_R16_Unorm:
    case DkImageFormat_R16_Snorm:
    case DkImageFormat_R16_Uint:
    case DkImageFormat_R16_Sint:
    case DkImageFormat_R32_Float:
    case DkImageFormat_R32_Uint:
    case DkImageFormat_R32_Sint:
    case DkImageFormat_RG8_Unorm:
    case DkImageFormat_RG8_Snorm:
    case DkImageFormat_RG8_Uint:
    case DkImageFormat_RG8_Sint:
    case DkImageFormat_RG16_Float:
    case DkImageFormat_RG16_Unorm:
    case DkImageFormat_RG16_Snorm:
    case DkImageFormat_RG16_Uint:
    case DkImageFormat_RG16_Sint:
    case DkImageFormat_RG32_Float:
    case DkImageFormat_RG32_Uint:
    case DkImageFormat_RG32_Sint:
    case DkImageFormat_RGBA8_Unorm:
    case DkImageFormat_RGBA8_Snorm:
    case DkImageFormat_RGBA8_Uint:
    case DkImageFormat_RGBA8_Sint:
    case DkImageFormat_RGBA16_Float:
    case DkImageFormat_RGBA16_Unorm:
    case DkImageFormat_RGBA16_Snorm:
    case DkImageFormat_RGBA16_Uint:
    case DkImageFormat_RGBA16_Sint:
    case DkImageFormat_RGBA32_Float:
    case DkImageFormat_RGBA32_Uint:
    case DkImageFormat_RGBA32_Sint:
    case DkImageFormat_RGB10A2_Unorm:
    case DkImageFormat_RG11B10_Float:
    case DkImageFormat_BGRA8_Unorm:
    case DkImageFormat_RGBX8_Unorm:
    case DkImageFormat_RGBA8_Unorm_sRGB:
    case DkImageFormat_BGRA8_Unorm_sRGB:
    case DkImageFormat_BGR565_Unorm:
    case DkImageFormat_BGR5_Unorm:
    case DkImageFormat_BGR5A1_Unorm:
        return true;
    default:
        return false;
    }
}

bool can_blit(DkImageFormat format) {
    return can_render(format) && !is_integer_format(format);
}

} // namespace renderer::deko3d
