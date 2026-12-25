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
#include <mem/functions.h>
#include <renderer/functions.h>
#include <renderer/shaders.h>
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

    SceGxmTextureFormat &hint = is_vertex ? context.shader_hints.vertex_textures[unit] : context.shader_hints.fragment_textures[unit];
    if (hint != format) {
        if (needs_other_shaders(hint, format))
            context.refresh_pipeline = true;
        hint = format;
    }

    DKState &state = context.state;
    DKTextureCache &texture_cache = state.texture_cache;
    const auto descriptor = std::bit_cast<std::array<uint32_t, 4>>(texture);
    const uint32_t descriptor_hash = (descriptor[0] * 0x9E3779B1U) ^ (descriptor[1] * 0x85EBCA77U) ^ (descriptor[2] * 0xC2B2AE3DU) ^ (descriptor[3] * 0x27D4EB2FU);
    DKContext::BoundTexture &bound = context.bound_textures[descriptor_hash >> 23];
    // the palette is checked each time
    const uint64_t palette_hash = TextureCache::get_palette_hash(texture, mem);
    const bool already_bound = bound.descriptor == descriptor && bound.scene_timestamp == context.scene_timestamp
        && bound.hash_generation == texture_cache.hash_generation && bound.cache_changes == texture_cache.cache_changes
        && bound.palette_hash == palette_hash;

    std::optional<TextureLookupResult> surface;
    SceGxmColorBaseFormat format_target_of_texture;
    TextureViewport texture_viewport{};

    // Surface-cache views are 2D and cannot be bound to cube samplers.
    const bool texture_is_cube = texture.texture_type() == SCE_GXM_TEXTURE_CUBE
        || texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY;

    // linear strided textures use the mag filter as the min filter too
    const bool point_sampled = (texture.mag_filter == SCE_GXM_TEXTURE_FILTER_POINT)
        && ((texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) || (texture.min_filter == SCE_GXM_TEXTURE_FILTER_POINT));

    if (!already_bound && renderer::texture::convert_base_texture_format_to_base_color_format(base_format, format_target_of_texture)) {
        // try to retrieve it from the color surface cache
        if (texture_is_cube)
            surface = state.surface_cache.retrieve_color_surface_as_cube_texture(texture, format_target_of_texture);
        else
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
        // integers, 32-bit float color formats and raw bits cannot be filtered, and surfaces have a single level
        const bool force_nearest = surface->is_raw_bits || is_integer_format(surface->format) || is_non_filterable_float_format(surface->format);
        texture_cache.cache_and_bind_sampler(texture, force_nearest, false);
        handle = dkMakeTextureHandle(surface->slot, texture_cache.get_retrieved_sampler());
    } else {
        renderer::texture::finish_writes_to_texture(state, mem, texture);
        texture_cache.cache_and_bind_texture(texture, mem);
        handle = dkMakeTextureHandle(texture_cache.current_texture->image.slot, texture_cache.get_retrieved_sampler());
        bound = { descriptor, context.scene_timestamp, texture_cache.hash_generation, texture_cache.cache_changes, palette_hash, handle };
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

void DKTextureCache::create_texture_image(DkImageFormat format, uint32_t width, uint32_t height, uint16_t mip_count, bool is_cube, const Swizzle &swizzle, uint32_t flags) {
    Image &image = current_texture->image;
    // the draws recorded so far can still read the old one
    state.destroy_image(image);
    current_texture->swizzle = swizzle;

    if (!state.create_image(image, format, width, height, flags, mip_count, is_cube))
        return;

    DkImageView view = image.view();
    std::copy(swizzle.begin(), swizzle.end(), view.swizzle);
    image.slot = state.allocate_image_slot(view);
}

// Small images are cheaper to convert on the CPU. Rectangles have a different
// swizzle above the last bit shared by the two coordinates.
static bool can_decode_p8(const SceGxmTexture &texture) {
    return texture.texture_type() == SCE_GXM_TEXTURE_SWIZZLED
        && gxm::get_base_format(gxm::get_format(texture)) == SCE_GXM_TEXTURE_BASE_FORMAT_P8
        && gxm::get_width(texture) >= 256 && gxm::get_width(texture) == gxm::get_height(texture);
}

static bool can_decode_pvrt(const SceGxmTexture &texture) {
    const auto type = texture.texture_type();
    if (type != SCE_GXM_TEXTURE_SWIZZLED && type != SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY)
        return false;
    const auto base = gxm::get_base_format(gxm::get_format(texture));
    if (base != SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP && base != SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP
        && base != SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP && base != SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP)
        return false;
    const uint32_t width = gxm::get_width(texture);
    const uint32_t height = gxm::get_height(texture);
    if (width == 0 || height == 0)
        return false;
    if (type == SCE_GXM_TEXTURE_SWIZZLED && ((width & (width - 1u)) != 0 || (height & (height - 1u)) != 0))
        return false;
    return true;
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

    const uint32_t flags = (can_decode_p8(gxm_texture) || can_decode_pvrt(gxm_texture)) ? DkImageFlags_UsageRender : 0;
    create_texture_image(dk_format, width, height, mip_count, is_cube, texture::translate_swizzle(format), flags);

    if (!gxm_texture.normalize_mode)
        LOG_ERROR("Unhandled unnormalized texture, please report it to the developers");
}

bool DKTextureCache::upload_texture_direct(const SceGxmTexture &texture, const MemState &mem) {
    if (can_decode_pvrt(texture) && state.shader_cache.pvrt_fragment.status.load() == ShaderStatus::Ready) {
        const Image &image = current_texture->image;
        const bool is_rgba8 = image.format == DkImageFormat_RGBA8_Unorm || image.format == DkImageFormat_RGBA8_Unorm_sRGB;
        const uint32_t bytes = renderer::texture::texture_source_size(texture);
        if (!image || image.is_cube || !is_rgba8 || image.mip_levels == 0 || bytes == 0
            || !is_valid_addr_range_size(mem, texture.data_addr << 2, bytes))
            return false;

        const auto base_format = gxm::get_base_format(gxm::get_format(texture));
        const bool is_2bpp = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP;
        const bool is_pvrt2 = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP;
        const uint32_t pvrt_flags = (is_2bpp ? 1u : 0u) | (is_pvrt2 ? 2u : 0u);
        const bool is_arb = texture.texture_type() == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY;
        const uint32_t block_width = is_2bpp ? 8u : 4u;
        const uint32_t block_height = 4u;
        const uint32_t block_shift = is_2bpp ? 5u : 4u;
        const uint32_t min_x = is_2bpp ? 16u : 8u;

        // Precompute mip offsets and ensure trailing small mips (< 8x8 or < 16x8) stay in-bounds.
        struct MipParams {
            uint32_t num_x_words;
            uint32_t num_y_words;
            uint32_t word_offset;
            uint32_t flags;
        };
        std::array<MipParams, 16> mip_params{};
        if (image.mip_levels > mip_params.size())
            return false;

        uint32_t w = image.width;
        uint32_t h = image.height;
        uint32_t lw = next_power_of_two(w);
        uint32_t lh = next_power_of_two(h);
        uint32_t offset = 0;
        uint32_t required_end = bytes;
        for (uint32_t mip = 0; mip < image.mip_levels; ++mip) {
            const uint32_t mem_w = align(is_arb ? next_power_of_two(w) : w, block_width);
            const uint32_t mem_h = align(is_arb ? next_power_of_two(h) : h, block_height);
            const uint32_t x_true = std::max(mem_w, min_x);
            const uint32_t y_true = std::max(mem_h, 8u);
            const uint32_t nx = x_true / block_width;
            const uint32_t ny = y_true / block_height;
            mip_params[mip] = { nx, ny, offset >> 2, pvrt_flags };
            required_end = std::max(required_end, offset + nx * ny * 8u);

            const uint32_t nb_pixels = align(lw, block_width) * align(lh, block_height);
            offset += (nb_pixels >> block_shift) * 8u;
            w /= 2;
            h /= 2;
            lw /= 2;
            lh /= 2;
        }

        constexpr uint32_t params_stride = 32u;
        const uint32_t params_total = image.mip_levels * params_stride;
        const uint32_t data_bytes = align(required_end, 4u);
        const uint32_t total_alloc = params_total + data_bytes;
        auto &staging = state.rings[RING_STAGING];
        if (total_alloc > staging.size() / 2)
            return false;

        DkGpuAddr address;
        uint8_t *const snapshot = staging.allocate(total_alloc, address);
        if (!snapshot)
            return false;
        LOG_INFO_ONCE("DK GPU PVRTC{} upload: {}x{} {}, {} mips, {} bytes", is_pvrt2 ? "-II" : "", image.width, image.height, is_2bpp ? "2bpp" : "4bpp", image.mip_levels, bytes);
        for (uint32_t mip = 0; mip < image.mip_levels; ++mip)
            memcpy(snapshot + mip * params_stride, &mip_params[mip], sizeof(MipParams));
        memcpy(snapshot + params_total, Ptr<const uint8_t>(texture.data_addr << 2).get(mem), bytes);
        if (data_bytes > bytes)
            memset(snapshot + params_total + bytes, 0, data_bytes - bytes);

        const DkCmdBuf cmd = state.pre_cmd;
        state.pre_draw_barrier();
        dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Shader);
        for (uint32_t mip = 0; mip < image.mip_levels; ++mip) {
            state.bind_word_copy(image, mip, state.shader_cache.pvrt_fragment.handle);
            const DkBufExtents buffers[] = { { address + mip * params_stride, sizeof(MipParams) }, { address + params_total, data_bytes } };
            dkCmdBufBindStorageBuffers(cmd, DkStage_Fragment, 0, buffers, 2);
            dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
        }
        dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
        return true;
    }

    if (!can_decode_p8(texture) || state.shader_cache.p8_fragment.status.load() != ShaderStatus::Ready)
        return false;

    // PlayStation All-Stars animates a 2048-square paletted texture. Keep one
    // snapshot of the indices and palette for all levels, then expand directly
    // into the sampled image so the normal mip and filter settings still apply.
    const Image &image = current_texture->image;
    const uint32_t bytes = renderer::texture::texture_source_size(texture);
    constexpr uint32_t palette_bytes = 256 * sizeof(uint32_t);
    auto &staging = state.rings[RING_STAGING];
    if (!image || bytes == 0 || bytes + palette_bytes > staging.size() / 2
        || !is_valid_addr_range_size(mem, texture.data_addr << 2, bytes)
        || !is_valid_addr_range_size(mem, texture.palette_addr << 6, palette_bytes))
        return false;

    DkGpuAddr address;
    uint8_t *const snapshot = staging.allocate(palette_bytes + bytes, address);
    if (!snapshot)
        return false;
    memcpy(snapshot, renderer::texture::get_texture_palette(texture, mem), palette_bytes);
    memcpy(snapshot + palette_bytes, Ptr<const uint8_t>(texture.data_addr << 2).get(mem), bytes);

    const DkCmdBuf cmd = state.pre_cmd;
    state.pre_draw_barrier();
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Shader);
    uint32_t offset = palette_bytes;
    for (uint32_t mip = 0; mip < image.mip_levels; ++mip) {
        const uint32_t side = image.width >> mip;
        const uint32_t size = align(side * side, 4u);
        state.bind_word_copy(image, mip, state.shader_cache.p8_fragment.handle);
        const DkBufExtents buffers[] = { { address, palette_bytes }, { address + offset, size } };
        dkCmdBufBindStorageBuffers(cmd, DkStage_Fragment, 0, buffers, 2);
        dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
        offset += size;
    }
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
    return true;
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
    uint32_t block_height = 1;
    uint32_t src_row_bytes;
    if (add_alpha) {
        row_bytes = pixels_per_stride * 4;
        src_row_bytes = pixels_per_stride * 3;
        upload_size = row_bytes * height;
    } else if (gxm::is_bcn_format(base_format) || (gxm::is_etc_format(base_format) && support_etc)) {
        block_height = 4;
        upload_size = renderer::texture::get_compressed_size(base_format, pixels_per_stride, height);
        row_bytes = (align(pixels_per_stride, 4) / 4) * get_bytes_per_block(image.format);
        src_row_bytes = row_bytes;
    } else if (renderer::texture::is_astc_format(base_format)) {
        upload_size = renderer::texture::get_compressed_size(base_format, pixels_per_stride, height);
        const auto [block_width, astc_block_height] = gxm::get_block_size(base_format);
        block_height = astc_block_height;
        row_bytes = ((pixels_per_stride + block_width - 1) / block_width) * get_bytes_per_block(image.format);
        src_row_bytes = row_bytes;
    } else {
        const uint32_t bytes_per_pixel = (gxm::bits_per_pixel(base_format) + 7) >> 3;
        row_bytes = pixels_per_stride * bytes_per_pixel;
        src_row_bytes = row_bytes;
        upload_size = row_bytes * height;
    }
    if (upload_size == 0)
        return;

    DkImageView view = image.view();
    view.mipLevelOffset = static_cast<uint8_t>(mip_index);
    view.mipLevelCount = 1;

    const auto upload_strip = [&](uint32_t y, uint32_t strip_h, const uint8_t *src_pixels, uint32_t strip_bytes) {
        DkGpuAddr address;
        uint8_t *const destination = state.rings[RING_STAGING].allocate(strip_bytes, address);
        if (!destination) {
            LOG_ERROR("No staging memory for a texture of {} bytes", strip_bytes);
            return false;
        }
        if (add_alpha) {
            const uint8_t *src = src_pixels;
            uint8_t *dst = destination;
            for (uint32_t i = 0; i < pixels_per_stride * strip_h; i++) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = 255;
                src += 3;
                dst += 4;
            }
        } else {
            memcpy(destination, src_pixels, strip_bytes);
        }
        const DkCopyBuf source{ address, row_bytes, 0 };
        const DkImageRect rect{ 0, y, static_cast<uint32_t>(face), width, strip_h, 1 };
        // before the draws of the scene
        state.pre_copy_barrier(true);
        dkCmdBufCopyBufferToImage(state.pre_cmd, &source, &view, &rect, 0);
        return true;
    };

    const uint32_t max_chunk = state.rings[RING_STAGING].size() / 2;
    if (upload_size <= max_chunk) {
        upload_strip(0, height, static_cast<const uint8_t *>(pixels), upload_size);
        return;
    }

    // Flush pending draws before streaming large textures in chunks across RING_STAGING.
    state.queue_commands();
    const uint32_t block_rows_per_chunk = std::max<uint32_t>(1, max_chunk / row_bytes);
    const uint32_t rows_per_chunk = block_rows_per_chunk * block_height;
    const uint8_t *const src_base = static_cast<const uint8_t *>(pixels);
    for (uint32_t y = 0; y < height; y += rows_per_chunk) {
        const uint32_t strip_h = std::min(rows_per_chunk, height - y);
        const uint32_t strip_block_rows = (strip_h + block_height - 1) / block_height;
        const uint32_t strip_bytes = strip_block_rows * row_bytes;
        const uint8_t *const strip_src = src_base + static_cast<size_t>(y / block_height) * src_row_bytes;
        if (!upload_strip(y, strip_h, strip_src, strip_bytes))
            return;
    }
}

void DKTextureCache::upload_done() {
}

bool DKTextureCache::texture_supports_linear_filter() {
    const DkImageFormat fmt = current_texture->image.format;
    return !is_integer_format(fmt) && !is_non_filterable_float_format(fmt);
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
