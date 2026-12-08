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

#include <renderer/deko3d/functions.h>
#include <renderer/deko3d/state.h>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <renderer/functions.h>
#include <util/align.h>
#include <util/log.h>

#include <array>
#include <bit>
#include <cstring>
#include <optional>

namespace renderer::deko3d {

// return if this format can be used to read a depth stencil buffer
// Only return the formats we support and make sense for now
// (technically we can read a D24S8 or D32 as R8R8R8R8, but it is not implemented
// yet and no game I am aware of does it)
static bool is_depth_stencil_compatible_format(SceGxmTextureBaseFormat format, bool &can_be_depth) {
    switch (format) {
        // D16 format
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
        // D32 format
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
        // D32M format
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
        // D24S8 format
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
        can_be_depth = true;
        [[fallthrough]];
        // 8bit stencil
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
        return true;
    default:
        return false;
    }
}

DKTextureCache::DKTextureCache(DKState &state)
    : state(state) {}

void DKTextureCache::cleanup() {
    // the GPU is idle
    for (auto &entry : textures) {
        if (entry.image)
            state.image_heap.free(entry.image.memory);
        entry.image = {};
    }
    current_texture = nullptr;
}

void sync_texture(DKContext &context, MemState &mem, std::size_t index, SceGxmTexture texture, const Config &config) {
    // start a new pass now if the macroblock changed, as surface copies are recorded for the one they are read in
    context.check_for_macroblock_change(false);

    const bool is_vertex = index >= SCE_GXM_MAX_TEXTURE_UNITS;
    const size_t unit = is_vertex ? index - SCE_GXM_MAX_TEXTURE_UNITS : index;

    const SceGxmTextureFormat format = gxm::get_format(texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    if (gxm::is_paletted_format(base_format) && texture.palette_addr == 0) {
        LOG_WARN("Ignoring null palette texture");
        return;
    }

    if (is_vertex)
        context.shader_hints.vertex_textures[unit] = format;
    else
        context.shader_hints.fragment_textures[unit] = format;

    DKState &state = context.state;
    DKTextureCache &texture_cache = state.texture_cache;
    const auto descriptor = std::bit_cast<std::array<uint32_t, 4>>(texture);
    const uint32_t descriptor_hash = (descriptor[0] * 0x9E3779B1U) ^ (descriptor[1] * 0x85EBCA77U) ^ (descriptor[2] * 0xC2B2AE3DU) ^ (descriptor[3] * 0x27D4EB2FU);
    DKContext::BoundTexture &bound = context.bound_textures[descriptor_hash >> 23];
    const bool already_bound = bound.descriptor == descriptor && bound.scene_timestamp == context.scene_timestamp
        && bound.hash_generation == texture_cache.hash_generation && bound.cache_changes == texture_cache.cache_changes;

    std::optional<TextureLookupResult> surface;
    SceGxmColorBaseFormat format_target_of_texture;
    TextureViewport texture_viewport{};

    // Surface-cache views are 2D and cannot be bound to cube samplers.
    const bool texture_is_cube = texture.texture_type() == SCE_GXM_TEXTURE_CUBE
        || texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY;

    // linear strided textures use the mag filter as the min filter too
    const bool point_sampled = (texture.mag_filter == SCE_GXM_TEXTURE_FILTER_POINT)
        && ((texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) || (texture.min_filter == SCE_GXM_TEXTURE_FILTER_POINT));

    if (!already_bound && !texture_is_cube && renderer::texture::convert_base_texture_format_to_base_color_format(base_format, format_target_of_texture)) {
        // try to retrieve it from the color surface cache
        surface = state.surface_cache.retrieve_color_surface_as_texture(texture, format_target_of_texture, &texture_viewport, point_sampled, !is_vertex);
    }

    bool is_depth_surface = false;
    if (!already_bound && !surface.has_value() && !texture_is_cube && is_depth_stencil_compatible_format(base_format, is_depth_surface)) {
        // Try to retrieve depth/stencil cache
        surface = state.surface_cache.retrieve_depth_stencil_as_texture(texture, &texture_viewport);
    }

    if (!is_vertex) {
        const uint32_t bit = 1U << index;
        uint32_t &surface_mask = context.curr_frag_ublock.base_block.surface_mask;
        const uint32_t old_surface_mask = surface_mask;
        if (surface.has_value() && surface->has_mipmaps)
            surface_mask |= bit;
        else
            surface_mask &= ~bit;
        // the pipeline is specialized on the units with an upscaled surface
        if (surface_mask != old_surface_mask)
            context.refresh_pipeline = true;
    }

    DkResHandle handle;
    if (already_bound) {
        handle = bound.handle;
    } else if (surface.has_value()) {
        // integers and raw bits cannot be filtered, and surfaces have a single level
        const bool force_nearest = surface->is_raw_bits || is_integer_format(surface->format);
        texture_cache.cache_and_bind_sampler(texture, force_nearest, false);
        handle = dkMakeTextureHandle(surface->slot, texture_cache.get_retrieved_sampler());
    } else {
        texture_cache.cache_and_bind_texture(texture, mem);
        handle = dkMakeTextureHandle(texture_cache.current_texture->image.slot, texture_cache.get_retrieved_sampler());
        // the palette is checked each time
        if (!gxm::is_paletted_format(base_format))
            bound = { descriptor, context.scene_timestamp, texture_cache.hash_generation, texture_cache.cache_changes, handle };
    }

    if (!is_vertex) {
        const bool is_typeless_cast = surface.has_value() && surface->is_typeless_cast;
        const bool cast_phase_hi = surface.has_value() && surface->cast_phase_hi;
        const bool is_cast_phase_view = surface.has_value() && surface->is_cast_phase_view;
        const bool is_raw_bits = surface.has_value() && surface->is_raw_bits;
        const uint32_t old_cast_units = context.curr_frag_ublock.cast_sampler_bits | context.curr_frag_ublock.cast_phase_bits | context.curr_frag_ublock.raw_cast_bits;
        context.curr_frag_ublock.set_cast_sampler_bit(index, is_typeless_cast, cast_phase_hi, is_cast_phase_view);
        context.curr_frag_ublock.set_raw_cast_bit(index, is_raw_bits);
        const uint32_t cast_units = context.curr_frag_ublock.cast_sampler_bits | context.curr_frag_ublock.cast_phase_bits | context.curr_frag_ublock.raw_cast_bits;
        if (cast_units != old_cast_units)
            context.refresh_pipeline = true;
    }

    DkResHandle &unit_handle = is_vertex ? context.vertex_textures[unit] : context.fragment_textures[unit];
    if (unit_handle != handle) {
        unit_handle = handle;
        if (is_vertex)
            context.vertex_textures_dirty = true;
        else
            context.fragment_textures_dirty = true;
    }

    if (state.features.use_texture_viewport) {
        if (is_vertex) {
            context.curr_vert_ublock.set_viewport_ratio(unit, texture_viewport.ratio);
            context.curr_vert_ublock.set_viewport_offset(unit, texture_viewport.offset);
        } else {
            context.curr_frag_ublock.set_viewport_ratio(unit, texture_viewport.ratio);
            context.curr_frag_ublock.set_viewport_offset(unit, texture_viewport.offset);
        }
    }
}

bool DKTextureCache::init(const bool hashless_texture_cache, const fs::path &texture_folder, const std::string_view game_id) {
    TextureCache::init(hashless_texture_cache, texture_folder, game_id, TEXTURE_SAMPLER_COUNT);
    backend = Backend::Deko3D;

    support_depth_linear_filtering = true;
    // depth is read as a float
    support_x8d24 = false;
    support_e5rgb9 = true;
    support_a2rgb10 = true;
    // PVRTC is mapped to RGBA8
    support_pvrt = false;
    support_dxt = true;
#ifdef __SWITCH2__
    support_astc = false;
#else
    support_astc = true;
#endif
    // the Vita stores ETC1 blocks as two little endian words
    support_etc = false;

    return true;
}

void DKTextureCache::select(size_t index, const SceGxmTexture &texture) {
    current_texture = &textures[index];
}

void DKTextureCache::create_texture_image(DkImageFormat format, uint32_t width, uint32_t height, uint16_t mip_count, bool is_cube, const Swizzle &swizzle) {
    Image &image = current_texture->image;
    // the draws recorded so far can still read the old one
    state.destroy_image(image);
    current_texture->swizzle = swizzle;

    if (!state.create_image(image, format, width, height, 0, mip_count, is_cube))
        return;

    DkImageView view = image.view();
    std::copy(swizzle.begin(), swizzle.end(), view.swizzle);
    image.slot = state.allocate_image_slot(view);
}

void DKTextureCache::configure_texture(const SceGxmTexture &gxm_texture) {
    const SceGxmTextureFormat format = gxm::get_format(gxm_texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);

    const bool is_cube = (gxm_texture.texture_type() == SCE_GXM_TEXTURE_CUBE || gxm_texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY);

    const uint32_t width = gxm::get_width(gxm_texture);
    const uint32_t height = gxm::get_height(gxm_texture);
    const uint16_t mip_count = renderer::texture::get_upload_mip(gxm_texture.true_mip_count(), width, height);

    DkImageFormat dk_format = texture::translate_format(base_format);
    if (gxm::is_etc_format(base_format) && !support_etc)
        // texture will be decompressed
        dk_format = DkImageFormat_RGBA8_Unorm;
    // Use a valid fallback for unsupported formats, including S5S5U6 and X8S8S8U8.
    if (dk_format == DkImageFormat_None)
        dk_format = DkImageFormat_RGBA8_Unorm;
    if (gxm_texture.gamma_mode)
        // formats without an sRGB sibling stay linear
        dk_format = linear_to_srgb(dk_format);

    create_texture_image(dk_format, width, height, mip_count, is_cube, texture::translate_swizzle(format));

    if (!gxm_texture.normalize_mode)
        LOG_ERROR("Unhandled unnormalized texture, please report it to the developers");
}

void DKTextureCache::upload_texture_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height,
    uint32_t mip_index, const void *pixels, int face, uint32_t pixels_per_stride) {
    Image &image = current_texture->image;
    if (!image || mip_index >= image.mip_levels)
        return;

    if (face > 0)
        face--;

    if (pixels_per_stride == 0)
        pixels_per_stride = width;

    // u8u8u8 textures get an alpha channel on their way to the GPU
    const bool add_alpha = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8;

    uint32_t upload_size;
    uint32_t row_bytes;
    if (add_alpha) {
        row_bytes = pixels_per_stride * 4;
        upload_size = row_bytes * height;
    } else if (gxm::is_bcn_format(base_format) || (gxm::is_etc_format(base_format) && support_etc)) {
        upload_size = renderer::texture::get_compressed_size(base_format, pixels_per_stride, height);
        row_bytes = (align(pixels_per_stride, 4) / 4) * get_bytes_per_block(image.format);
    } else if (renderer::texture::is_astc_format(base_format)) {
        upload_size = renderer::texture::get_compressed_size(base_format, pixels_per_stride, height);
        const uint32_t block_width = gxm::get_block_size(base_format).first;
        row_bytes = ((pixels_per_stride + block_width - 1) / block_width) * get_bytes_per_block(image.format);
    } else {
        const uint32_t bytes_per_pixel = (gxm::bits_per_pixel(base_format) + 7) >> 3;
        row_bytes = pixels_per_stride * bytes_per_pixel;
        upload_size = row_bytes * height;
    }
    if (upload_size == 0)
        return;

    DkGpuAddr address;
    uint8_t *const destination = state.rings[RING_STAGING].allocate(upload_size, address);
    if (!destination) {
        LOG_ERROR("No staging memory for a texture of {} bytes", upload_size);
        return;
    }

    if (add_alpha) {
        const uint8_t *src = static_cast<const uint8_t *>(pixels);
        uint8_t *dst = destination;
        for (uint32_t i = 0; i < pixels_per_stride * height; i++) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            dst[3] = 255;
            src += 3;
            dst += 4;
        }
    } else {
        memcpy(destination, pixels, upload_size);
    }

    DkImageView view = image.view();
    view.mipLevelOffset = static_cast<uint8_t>(mip_index);
    view.mipLevelCount = 1;
    const DkCopyBuf source{ address, row_bytes, 0 };
    const DkImageRect rect{ 0, 0, static_cast<uint32_t>(face), width, height, 1 };
    // before the draws of the scene
    state.pre_copy_barrier(true);
    dkCmdBufCopyBufferToImage(state.pre_cmd, &source, &view, &rect, 0);
}

void DKTextureCache::upload_done() {
}

bool DKTextureCache::texture_supports_linear_filter() {
    return !is_integer_format(current_texture->image.format);
}

void DKTextureCache::configure_sampler(size_t index, const SceGxmTexture &texture, bool no_linear, bool has_mipmaps) {
    // linear strided textures use the mag filter as the min filter too
    const bool is_linear_strided = texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED;

    const SceGxmTextureAddrMode uaddr = static_cast<SceGxmTextureAddrMode>(texture.uaddr_mode);
    const SceGxmTextureAddrMode vaddr = static_cast<SceGxmTextureAddrMode>(texture.vaddr_mode);
    SceGxmTextureFilter mag_filter = static_cast<SceGxmTextureFilter>(texture.mag_filter);
    SceGxmTextureFilter min_filter = is_linear_strided ? mag_filter : static_cast<SceGxmTextureFilter>(texture.min_filter);

    if (no_linear) {
        min_filter = SCE_GXM_TEXTURE_FILTER_POINT;
        mag_filter = SCE_GXM_TEXTURE_FILTER_POINT;
    }

    DkSampler sampler;
    dkSamplerDefaults(&sampler);
    sampler.magFilter = texture::translate_filter(mag_filter);
    sampler.minFilter = texture::translate_filter(min_filter);
    sampler.mipFilter = texture::translate_mip_filter(texture.mip_filter && !no_linear);
    sampler.wrapMode[0] = texture::translate_address_mode(uaddr);
    sampler.wrapMode[1] = texture::translate_address_mode(vaddr);
    sampler.wrapMode[2] = DkWrapMode_Repeat;
    sampler.lodBias = (static_cast<float>(texture.lod_bias) - 31.f) / 8.f;
    sampler.lodClampMin = static_cast<float>(texture.true_lod_min());

    // textures that are point-sampled or have no mipmaps (lookup tables...) can contain data other than color
    const bool anisotropy = !no_linear && (anisotropic_filtering > 1) && (sampler.magFilter != DkFilter_Nearest || sampler.minFilter != DkFilter_Nearest)
        && has_mipmaps;
    sampler.maxAnisotropy = anisotropy ? static_cast<float>(anisotropic_filtering) : 1.0f;

    // the least recently used of a thousand samplers, no pending draw reads it
    state.write_sampler(static_cast<uint32_t>(index) + 1, sampler);
    dkCmdBufBarrier(state.cmd, DkBarrier_None, DkInvalidateFlags_Descriptors);
}

// replacement textures have the channels of the Vulkan formats
static Swizzle to_format_channels(Swizzle swizzle, SceGxmTextureBaseFormat base_format) {
    for (DkImageSwizzle &channel : swizzle) {
        if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4) {
            // RGBA4 has its nibbles in the reverse order
            switch (channel) {
            case DkImageSwizzle_Red: channel = DkImageSwizzle_Alpha; break;
            case DkImageSwizzle_Green: channel = DkImageSwizzle_Blue; break;
            case DkImageSwizzle_Blue: channel = DkImageSwizzle_Green; break;
            case DkImageSwizzle_Alpha: channel = DkImageSwizzle_Red; break;
            default: break;
            }
        } else if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10) {
            // RGB10A2 has red in its low bits
            if (channel == DkImageSwizzle_Red)
                channel = DkImageSwizzle_Blue;
            else if (channel == DkImageSwizzle_Blue)
                channel = DkImageSwizzle_Red;
        }
    }
    return swizzle;
}

void DKTextureCache::import_configure_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, bool is_srgb, uint16_t nb_components, uint16_t mipcount, bool swap_rb) {
    const bool is_cube = current_info->texture.texture_type() == SCE_GXM_TEXTURE_CUBE || current_info->texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY;

    DkImageFormat dk_format = texture::translate_format(base_format);
    if (dk_format == DkImageFormat_None)
        dk_format = DkImageFormat_RGBA8_Unorm;
    if (is_srgb)
        dk_format = linear_to_srgb(dk_format);

    if (nb_components <= 2) {
        // use the real swizzle
        create_texture_image(dk_format, width, height, mipcount, is_cube, texture::translate_swizzle(gxm::get_format(current_info->texture)));
        return;
    }

    Swizzle swizzle = rgba_mapping;
    if (nb_components == 3)
        swizzle[3] = DkImageSwizzle_One;

    // u5u6u5 is stored as bgr
    if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5)
        swap_rb = !swap_rb;

    // this format is stored as abgr
    if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4) {
        std::swap(swizzle[0], swizzle[3]);
        std::swap(swizzle[1], swizzle[2]);
    }

    if (swap_rb)
        std::swap(swizzle[0], swizzle[2]);

    create_texture_image(dk_format, width, height, mipcount, is_cube, to_format_channels(swizzle, base_format));
}

} // namespace renderer::deko3d
