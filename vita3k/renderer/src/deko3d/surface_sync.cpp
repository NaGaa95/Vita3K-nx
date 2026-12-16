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

#include <renderer/deko3d/surface_cache.h>

#include <renderer/deko3d/state.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <renderer/texture/packed.h>
#include <renderer/texture/readback.h>
#include <util/change_hash.h>
#include <util/log.h>
#include <util/vector_utils.h>

#include <switch.h>

#include <algorithm>
#include <array>
#include <cmath>

extern "C" {
#include <libswscale/swscale.h>
}

namespace renderer::deko3d {

static bool format_support_swizzle(SceGxmColorBaseFormat format) {
    // do we support something more than the identity swizzle
    // for now we do not support any texture whose component size
    // are all not the same or not a multiple of a byte
    return format != SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10
        && format != SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10
        && format != SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4
        && format != SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5
        && format != SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9
        && format != SCE_GXM_COLOR_BASE_FORMAT_F11F11F10
        && format != SCE_GXM_COLOR_BASE_FORMAT_U5U6U5;
}

static bool format_need_additional_memory(SceGxmColorBaseFormat format) {
    // we are using 4-component surfaces to emulate them
    // so we can't simply use the allocated memory for them
    return format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8;
}

static bool is_rgba8(DkImageFormat format) {
    return format == DkImageFormat_RGBA8_Unorm || format == DkImageFormat_RGBA8_Unorm_sRGB;
}

static bool surface_is_repacked_u4u4u4u4(const ColorSurfaceCacheInfo &surface) {
    return surface.format == SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4 && is_rgba8(surface.texture.format);
}

static bool surface_is_repacked_float(const ColorSurfaceCacheInfo &surface) {
    return surface.texture.format == DkImageFormat_RGBA16_Float
        && (surface.format == SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10
            || surface.format == SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9);
}

// The image has red in the low bits. For the other order of the format, red and blue are swapped on write-back.
static bool surface_needs_10_bit_swap(const ColorSurfaceCacheInfo &surface) {
    return surface.format == SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10 && surface.swizzle[0] != DkImageSwizzle_Red;
}

static uint64_t hash_synced_surface(const MemState &mem, const ColorSurfaceCacheInfo &info) {
    const uint8_t *bytes = info.data.cast<const uint8_t>().get(mem);
    if (!bytes || info.total_bytes == 0)
        return 0;
    return change_hash(bytes, info.total_bytes);
}

// the queue only refuses requests once aborted, the callback is then destroyed without being run
static void push_callback(DKState &state, CallbackRequestFunction &&callback) {
    auto request = std::make_unique<CallbackRequestFunction>(std::move(callback));
    if (state.request_queue.push(CallbackRequest{ request.get() }))
        request.release();
}

static void pack_float_surface(uint8_t *dst, const uint8_t *src, const ColorSurfaceCacheInfo &surface, const DkScissor &region) {
    using renderer::texture::PackedColorOrder;
    PackedColorOrder order = PackedColorOrder::ABGR;
    switch (surface.swizzle[0]) {
    case DkImageSwizzle_Blue: order = PackedColorOrder::ARGB; break;
    case DkImageSwizzle_Alpha: order = PackedColorOrder::RGBA; break;
    case DkImageSwizzle_Green: order = PackedColorOrder::BGRA; break;
    default: break;
    }
    const uint32_t pixel_stride = surface.stride_bytes / sizeof(uint32_t);
    for (uint32_t y = region.y; y < region.y + region.height; ++y) {
        const uint8_t *const src_row = src + (size_t(y) * pixel_stride + region.x) * 4 * sizeof(uint16_t);
        uint8_t *const dst_row = dst + size_t(y) * surface.stride_bytes + region.x * sizeof(uint32_t);
        if (surface.format == SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9)
            renderer::texture::pack_se5m9m9m9_row(dst_row, src_row, region.width, surface.swizzle[0] == DkImageSwizzle_Blue);
        else
            renderer::texture::pack_u2f10f10f10_row(dst_row, src_row, region.width, order);
    }
}

static uint8_t unorm8_to_unorm4(uint8_t value) {
    return static_cast<uint8_t>((static_cast<uint32_t>(value) * 15 + 127) / 255);
}

// the swizzle is the one of a texture that has red in its low bits
static void pack_rgba8_to_u4u4u4u4(uint8_t *dst, const uint8_t *src, uint32_t pixel_stride, const DkScissor &region, const Swizzle &swizzle) {
    const Swizzle mapping = color_to_texture_swizzle(swizzle, rgba_mapping);
    std::array<uint32_t, 4> channels;
    for (size_t i = 0; i < channels.size(); ++i) {
        if (mapping[i] < DkImageSwizzle_Red || mapping[i] > DkImageSwizzle_Alpha) {
            LOG_ERROR_ONCE("Unsupported RGBA4444 surface swizzle");
            return;
        }
        channels[i] = static_cast<uint32_t>(mapping[i]) - static_cast<uint32_t>(DkImageSwizzle_Red);
    }

    for (uint32_t y = region.y; y < region.y + region.height; ++y) {
        uint8_t *dst_row = dst + static_cast<size_t>(y) * pixel_stride * sizeof(uint16_t);
        const uint8_t *src_row = src + static_cast<size_t>(y) * pixel_stride * 4;

        for (uint32_t x = region.x; x < region.x + region.width; ++x) {
            const uint8_t c0 = unorm8_to_unorm4(src_row[x * 4 + channels[0]]);
            const uint8_t c1 = unorm8_to_unorm4(src_row[x * 4 + channels[1]]);
            const uint8_t c2 = unorm8_to_unorm4(src_row[x * 4 + channels[2]]);
            const uint8_t c3 = unorm8_to_unorm4(src_row[x * 4 + channels[3]]);
            const uint16_t packed = static_cast<uint16_t>(c0 | (c1 << 4) | (c2 << 8) | (c3 << 12));
            memcpy(dst_row + x * sizeof(packed), &packed, sizeof(packed));
        }
    }
}

template <typename T>
static void swizzle_text_T_2(T *pixels, uint32_t nb_pixel) {
    for (uint32_t i = 0; i < nb_pixel; i++) {
        std::swap(pixels[2 * i], pixels[2 * i + 1]);
    }
}

template <typename T, size_t type>
static void swizzle_text_T_4(T *pixels, uint32_t nb_pixel) {
    for (uint32_t i = 0; i < nb_pixel; i++) {
        if constexpr (type == 0) {
            // BGRA
            std::swap(pixels[4 * i], pixels[4 * i + 2]);
        } else if constexpr (type == 1) {
            // ABGR
            std::swap(pixels[4 * i], pixels[4 * i + 3]);
            std::swap(pixels[4 * i + 1], pixels[4 * i + 2]);
        } else {
            // ARGB
            T copy[] = { pixels[4 * i],
                pixels[4 * i + 1],
                pixels[4 * i + 2],
                pixels[4 * i + 3] };
            pixels[4 * i] = copy[3];
            pixels[4 * i + 1] = copy[0];
            pixels[4 * i + 2] = copy[1];
            pixels[4 * i + 3] = copy[2];
        }
    }
}

template <typename T>
static void swizzle_text_T(T *pixels, uint32_t nb_pixel, const ColorSurfaceCacheInfo *surface) {
    // there can only be 2 or 4 component textures here
    if (get_component_count(surface->texture.format) == 2) {
        swizzle_text_T_2<T>(pixels, nb_pixel);
    } else {
        // find the swizzle
        // swizzles are inversed
        switch (surface->swizzle[0]) {
        case DkImageSwizzle_Blue:
            // BGRA
            swizzle_text_T_4<T, 0>(pixels, nb_pixel);
            break;
        case DkImageSwizzle_Alpha:
            // ABGR
            swizzle_text_T_4<T, 1>(pixels, nb_pixel);
            break;
        case DkImageSwizzle_Green:
            // ARGB
            swizzle_text_T_4<T, 2>(pixels, nb_pixel);
            break;
        default:
            // RGBA, nothing to swap
            break;
        }
    }
}

std::map<Address, ColorSurfaceCacheInfo *>::iterator DKSurfaceCache::find_color_surface_containing(Address address, uint32_t size) {
    // Small reads keep to the exact-match path; this is here for whole sub-rectangles of a target.
    constexpr uint32_t min_surface_read_size = KiB(16);
    if (size < min_surface_read_size)
        return color_address_lookup.end();

    const auto contains = [&](const std::map<Address, ColorSurfaceCacheInfo *>::iterator &candidate) {
        return address >= candidate->first
            && static_cast<uint64_t>(address) + size <= static_cast<uint64_t>(candidate->first) + candidate->second->total_bytes;
    };

    // The nearest base at or below the address is the likeliest owner, and one older entry can
    // still contain it when two surfaces overlap.
    auto it = color_address_lookup.upper_bound(address);
    for (int step = 0; step < 2; step++) {
        if (it == color_address_lookup.begin())
            break;
        --it;
        if (contains(it))
            return it;
    }
    return color_address_lookup.end();
}

DkBufExtents DKSurfaceCache::retrieve_color_surface_as_buffer(Address address, uint32_t size) {
    if (size == 0 || color_address_lookup.empty())
        return {};

    // Look for a cached linear color surface covering the start of the read.
    // Shaders may declare a storage buffer larger than the surface itself,
    // so match the start address rather than requiring address + size to fit.
    auto it = color_address_lookup.upper_bound(address);
    ColorSurfaceCacheInfo *matched = nullptr;
    Address base = 0;
    for (int step = 0; step < 2; step++) {
        if (it == color_address_lookup.begin())
            break;
        --it;
        if (address >= it->first
            && static_cast<uint64_t>(address) < static_cast<uint64_t>(it->first) + it->second->total_bytes) {
            base = it->first;
            matched = it->second;
            break;
        }
    }
    if (!matched)
        return {};

    ColorSurfaceCacheInfo &surface = *matched;
    if (!surface.texture || surface.dirty)
        return {};
    if (surface.last_frame_rendered + MAX_FRAMES_RENDERING <= state.frame_timestamp)
        return {};
    if (surface.last_frame_cpu_written >= surface.last_frame_rendered)
        return {};
    if (surface.tiling != SurfaceTiling::Linear)
        return {};

    const uint32_t guest_bpp = gxm::bits_per_pixel(surface.format) / 8;
    const uint32_t host_bpp = get_bytes_per_block(surface.texture.format);
    if (!guest_bpp || host_bpp != guest_bpp || surface.stride_bytes == 0 || surface.stride_bytes % guest_bpp != 0)
        return {};

    const bool direct_mapping = !format_need_additional_memory(surface.format)
        && !surface_is_repacked_u4u4u4u4(surface)
        && !surface_is_repacked_float(surface)
        && surface.swizzle[0] == DkImageSwizzle_Red;
    if (!direct_mapping)
        return {};

    const uint32_t offset = address - base;
    if ((offset & 3U) != 0)
        return {};
    const uint32_t minimum_read_size = std::min<uint32_t>(KiB(16), surface.stride_bytes);
    if (offset != 0 && size < minimum_read_size)
        return {};

    const uint32_t copy_width = surface.bound_width ? surface.bound_width : surface.original_width;
    const uint32_t copy_height = surface.bound_height ? surface.bound_height : surface.original_height;
    const uint32_t copy_size = surface.stride_bytes * copy_height;
    if (copy_width == 0 || copy_height == 0 || surface.stride_bytes < copy_width * guest_bpp || offset >= copy_size)
        return {};

    if (surface.gpu_read_buffer && surface.gpu_read_buffer.size < copy_size) {
        Block old_buffer = surface.gpu_read_buffer;
        surface.gpu_read_buffer = {};
        surface.gpu_read_scene = 0;
        surface.gpu_read_draw = 0;
        state.defer([old_buffer]() mutable { old_buffer.destroy(); });
    }
    if (!surface.gpu_read_buffer
        && !surface.gpu_read_buffer.create(state.device, copy_size, DkMemBlockFlags_GpuCached))
        return {};

    DKContext *context = static_cast<DKContext *>(state.context);
    const bool is_same_image = context->current_color_image == &surface.texture;
    const bool need_copy = (surface.gpu_read_scene != surface.written_scene)
        || (is_same_image && context->scene_has_unsynced_color_draw && surface.gpu_read_draw != context->draw_sequence);
    if (need_copy) {
        const DkCmdBuf target_cmd = is_same_image ? state.cmd : state.pre_cmd;
        dkCmdBufBarrier(target_cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);

        const Image *source_image = &surface.texture;
        if (state.res_multiplier != 1.0f) {
            if (!can_blit(surface.texture.format))
                return {};

            Image &blit_image = surface.blit_image;
            if (blit_image && blit_image.format != surface.texture.format)
                state.destroy_image(blit_image);
            if (!blit_image && !state.create_image(blit_image, surface.texture.format, surface.original_width, surface.original_height, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine))
                return {};

            const uint32_t src_width = std::clamp<uint32_t>(static_cast<uint32_t>(std::ceil(copy_width * state.res_multiplier)), 1U, surface.width);
            const uint32_t src_height = std::clamp<uint32_t>(static_cast<uint32_t>(std::ceil(copy_height * state.res_multiplier)), 1U, surface.height);
            DkImageView src_view = surface.texture.view();
            DkImageView dst_view = blit_image.view();
            if (surface.raw_bits)
                src_view.format = dst_view.format = DkImageFormat_RGBA16_Unorm;
            const DkImageRect src_rect{ 0, 0, 0, src_width, src_height, 1 };
            const DkImageRect dst_rect{ 0, 0, 0, copy_width, copy_height, 1 };
            if (is_same_image)
                state.blit_barrier();
            else
                state.pre_blit_barrier();
            dkCmdBufBlitImage(target_cmd, &src_view, &src_rect, &dst_view, &dst_rect, DkBlitFlag_FilterNearest, 0);
            source_image = &blit_image;
        }

        const DkImageView view = source_image->view();
        const DkImageRect rect{ 0, 0, 0, copy_width, copy_height, 1 };
        const DkCopyBuf destination{ surface.gpu_read_buffer.gpu, surface.stride_bytes, 0 };
        if (is_same_image)
            state.copy_barrier();
        else
            state.pre_copy_barrier();
        dkCmdBufCopyImageToBuffer(target_cmd, &view, &rect, &destination, 0);
        dkCmdBufBarrier(target_cmd, DkBarrier_Full, DkInvalidateFlags_Shader);

        surface.gpu_read_scene = surface.written_scene;
        surface.gpu_read_draw = is_same_image ? context->draw_sequence : 0;
    }

    return DkBufExtents{
        surface.gpu_read_buffer.gpu + offset,
        std::min<uint32_t>(size, copy_size - offset),
    };
}

void DKSurfaceCache::note_cpu_write(const Address address) {
    auto it = color_address_lookup.upper_bound(address);
    if (it == color_address_lookup.begin())
        return;
    --it;
    if (it->first + it->second->total_bytes > address) {
        it->second->last_frame_cpu_written = state.frame_timestamp;
        it->second->dirty = true;
    }
}

bool DKSurfaceCache::check_for_surface(MemState &mem, Address source_address, CallbackRequestFunction &callback, Address target_address, uint32_t source_size) {
    if (state.disable_surface_sync)
        return false;

    if (target_address)
        note_cpu_write(target_address);

    if (vector_utils::find_index(cpu_surfaces_changed, source_address) != -1) {
        // there is a transfer operation pending on this surface, just add the callback after and we are done
        push_callback(state, std::move(callback));

        if (target_address)
            cpu_surfaces_changed.push_back(target_address);
        return true;
    }

    auto it = color_address_lookup.find(source_address);
    if (it == color_address_lookup.end()) {
        // A downscale reads from the first pixel of its region, so a sub-rectangle of a render
        // target starts past the surface base and would otherwise read stale guest memory.
        it = find_color_surface_containing(source_address, source_size);
        if (it == color_address_lookup.end())
            return false;
    }

    auto &surface = *it->second;
    // if the frame is already rendered skip
    // Note: that's not the best behavior but it should be fine
    // also it prevents invalidated surfaces from causing issues
    if (surface.last_frame_rendered + MAX_FRAMES_RENDERING <= state.frame_timestamp)
        return false;

    // With surface_sync_max_pixels, its scene ends write it back whole from now on
    surface.memory_read_seen = true;

    // we found something
    if (!surface.need_surface_sync || surface.writeback_partial) {
        // write the surface back first, the callback runs after that
        surface.need_surface_sync = true;

        // the surface of the scene being drawn is still to be written back
        ColorSurfaceCacheInfo *const scene_surface = last_written_surface;
        last_written_surface = &surface;
        BufferSyncRequest copy{};
        ColorSurfaceCacheInfo *const synced = perform_surface_sync(copy);
        last_written_surface = scene_surface;

        if (synced) {
            const DkFence fence = state.submit();
            state.request_queue.push(FenceWaitRequest{ fence });
            send_surface_sync(*synced, copy);
            state.release_readback();
        }
    }

    // now push the callback
    push_callback(state, std::move(callback));

    if (target_address)
        cpu_surfaces_changed.push_back(target_address);

    return true;
}

void DKSurfaceCache::send_surface_sync(ColorSurfaceCacheInfo &surface, const BufferSyncRequest &copy) {
    if (surface.need_post_surface_sync)
        state.request_queue.push(PostSurfaceSyncRequest{ &surface, surface.generation, surface.sync_generation, surface.synced_rect, copy.source, copy.size, surface.writeback_partial });
    else if (copy.size != 0)
        state.request_queue.push(copy);
}

ColorSurfaceCacheInfo *DKSurfaceCache::perform_surface_sync(BufferSyncRequest &copy, const bool scene_end) {
    if (last_written_surface == nullptr || !last_written_surface->need_surface_sync || !last_written_surface->texture)
        return nullptr;

    ColorSurfaceCacheInfo &surface = *last_written_surface;
    DKContext *context = static_cast<DKContext *>(state.context);

    const uint32_t guest_bpp = gxm::bits_per_pixel(surface.format) / 8;
    const renderer::texture::ReadbackRows whole_rows{ surface.stride_bytes, uint32_t(surface.original_width) * guest_bpp, surface.original_height };
    const auto readback_size = whole_rows.span_size();
    if (!guest_bpp || surface.stride_bytes % guest_bpp || !readback_size
        || !is_valid_addr_range_size(context->mem, surface.data.address(), *readback_size)) {
        LOG_ERROR("Invalid color surface readback dimensions");
        return nullptr;
    }
    if (context->record.color_surface.data.address() == surface.data.address()) {
        note_scene_draw_rect(context->draw_rect_x0, context->draw_rect_y0,
            context->draw_rect_x1, context->draw_rect_y1);
    }

    // this works for surface swizzles
    bool is_swizzle_identity = surface.swizzle[0] == DkImageSwizzle_Red;
    const bool swap_10_bit = surface_needs_10_bit_swap(surface);
    if (!is_swizzle_identity && !swap_10_bit && !format_support_swizzle(surface.format) && !surface_is_repacked_u4u4u4u4(surface)) {
        LOG_WARN_ONCE("Surface sync with swizzle is not supported for a packed format");
        is_swizzle_identity = true;
    }

    const uint32_t pixel_stride = surface.stride_bytes / guest_bpp;
    // the image has another texel size than guest memory
    const bool is_repacked = format_need_additional_memory(surface.format)
        || surface_is_repacked_u4u4u4u4(surface)
        || surface_is_repacked_float(surface);
    const bool can_clamp = state.surface_sync_clamp_rt && !is_repacked && is_swizzle_identity;

    int32_t sync_x0 = 0;
    int32_t sync_y0 = 0;
    int32_t sync_x1 = surface.original_width;
    int32_t sync_y1 = surface.original_height;

    // With surface_sync_max_pixels, a scene end only writes back what its small draws covered (a luminance or mip
    // chain level) and at most every few frames, until something is seen reading the memory of the surface.
    bool rect_only = false;
    if (scene_end && state.surface_sync_max_pixels.load(std::memory_order_relaxed) != 0 && !surface.memory_read_seen
        && context->record.color_surface.data.address() == surface.data.address()) {
        constexpr uint64_t frames_between_syncs = 8;
        constexpr int32_t tile_size = 32;
        const float scale = state.res_multiplier * tile_size;
        const auto to_tile = [&](const float position, const uint16_t size) { return std::clamp(static_cast<int32_t>(position) * tile_size, 0, static_cast<int32_t>(size)); };
        const bool has_small_draws = context->small_draw_x1 > context->small_draw_x0 && context->small_draw_y1 > context->small_draw_y0;
        const int32_t small_x0 = has_small_draws ? to_tile(std::floor(context->small_draw_x0 / scale), surface.original_width) : 0;
        const int32_t small_y0 = has_small_draws ? to_tile(std::floor(context->small_draw_y0 / scale), surface.original_height) : 0;
        const int32_t small_x1 = has_small_draws ? to_tile(std::ceil(context->small_draw_x1 / scale), surface.original_width) : 0;
        const int32_t small_y1 = has_small_draws ? to_tile(std::ceil(context->small_draw_y1 / scale), surface.original_height) : 0;
        if (small_x1 <= small_x0 || small_y1 <= small_y0 || state.frame_timestamp < surface.next_partial_sync_frame) {
            surface.writeback_partial = true;
#ifdef VITA3K_IDENTITY_MEMORY
            arm_write_watch(context->mem, surface);
#endif
            return nullptr;
        }
        surface.next_partial_sync_frame = state.frame_timestamp + frames_between_syncs;
        // the other converted formats go back whole
        rect_only = is_swizzle_identity && (!is_repacked || surface_is_repacked_float(surface));
        if (rect_only) {
            sync_x0 = small_x0;
            sync_y0 = small_y0;
            sync_x1 = small_x1;
            sync_y1 = small_y1;
        }
    }

    if (can_clamp && !rect_only) {
        if (surface.rendered_w > 0)
            sync_x1 = std::min(sync_x1, static_cast<int32_t>(surface.rendered_w));
        if (surface.rendered_h > 0)
            sync_y1 = std::min(sync_y1, static_cast<int32_t>(surface.rendered_h));

        sync_x0 = std::max(sync_x0, surface.written_x0);
        sync_y0 = std::max(sync_y0, surface.written_y0);
        sync_x1 = std::min(sync_x1, surface.written_x1);
        sync_y1 = std::min(sync_y1, surface.written_y1);
        if (sync_x1 <= sync_x0 || sync_y1 <= sync_y0)
            return nullptr;
    }
    // Never past the size the game last bound (Madden NFL 13 crashed when a
    // smaller re-bind was written back at the old size).
    if (surface.bound_width > 0 && surface.bound_height > 0) {
        sync_x1 = std::min(sync_x1, static_cast<int32_t>(surface.bound_width));
        sync_y1 = std::min(sync_y1, static_cast<int32_t>(surface.bound_height));
        if (sync_x1 <= sync_x0 || sync_y1 <= sync_y0)
            return nullptr;
    }

    const uint32_t sync_width = static_cast<uint32_t>(sync_x1 - sync_x0);
    const uint32_t sync_height = static_cast<uint32_t>(sync_y1 - sync_y0);
    const bool clamp_sync = sync_x0 != 0 || sync_y0 != 0
        || sync_width != surface.original_width
        || sync_height != surface.original_height;

    const uint32_t host_bpp = get_bytes_per_block(surface.texture.format);
    const uint32_t row_bytes = pixel_stride * host_bpp;
    const renderer::texture::ReadbackRows copied_rows{ row_bytes, sync_width * host_bpp, sync_height };
    const auto copied_size = copied_rows.span_size();
    if (!copied_size || (!is_repacked && host_bpp != guest_bpp))
        return nullptr;

    const DkCmdBuf cmd = state.cmd;
    const Image *source_image = &surface.texture;

    if (state.res_multiplier != 1.0f) {
        // scale back the image using a blit command first
        if (!can_blit(surface.texture.format)) {
            LOG_ERROR_ONCE("A surface of this format cannot be scaled back to be written to the memory of the game");
            return nullptr;
        }

        Image &blit_image = surface.blit_image;
        if (blit_image && blit_image.format != surface.texture.format)
            state.destroy_image(blit_image);
        if (!blit_image && !state.create_image(blit_image, surface.texture.format, surface.original_width, surface.original_height, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine))
            return nullptr;

        int32_t src_x0 = 0;
        int32_t src_y0 = 0;
        int32_t src_x1 = surface.width;
        int32_t src_y1 = surface.height;
        if (clamp_sync) {
            src_x0 = static_cast<int32_t>(std::floor(sync_x0 * state.res_multiplier));
            src_y0 = static_cast<int32_t>(std::floor(sync_y0 * state.res_multiplier));
            src_x1 = static_cast<int32_t>(std::ceil(sync_x1 * state.res_multiplier));
            src_y1 = static_cast<int32_t>(std::ceil(sync_y1 * state.res_multiplier));
            src_x0 = std::clamp(src_x0, 0, static_cast<int32_t>(surface.width));
            src_y0 = std::clamp(src_y0, 0, static_cast<int32_t>(surface.height));
            src_x1 = std::clamp(src_x1, 0, static_cast<int32_t>(surface.width));
            src_y1 = std::clamp(src_y1, 0, static_cast<int32_t>(surface.height));
        }
        if (src_x1 <= src_x0 || src_y1 <= src_y0)
            return nullptr;

        DkImageView src_view = surface.texture.view();
        DkImageView dst_view = blit_image.view();
        if (surface.raw_bits)
            // no float conversion
            src_view.format = dst_view.format = DkImageFormat_RGBA16_Unorm;
        const DkImageRect src_rect{ static_cast<uint32_t>(src_x0), static_cast<uint32_t>(src_y0), 0,
            static_cast<uint32_t>(src_x1 - src_x0), static_cast<uint32_t>(src_y1 - src_y0), 1 };
        const DkImageRect dst_rect{ static_cast<uint32_t>(sync_x0), static_cast<uint32_t>(sync_y0), 0, sync_width, sync_height, 1 };
        state.blit_barrier();
        // Apply nearest filter for the time being, linear might be better if we have no data in the texture tho
        dkCmdBufBlitImage(cmd, &src_view, &src_rect, &dst_view, &dst_rect, DkBlitFlag_FilterNearest, 0);
        source_image = &blit_image;
    }

    DkGpuAddr address;
    const uint8_t *const bytes = state.rings[RING_READBACK].allocate(*copied_size, address);
    if (!bytes)
        return nullptr;

    const DkImageView view = source_image->view();
    const DkImageRect rect{ static_cast<uint32_t>(sync_x0), static_cast<uint32_t>(sync_y0), 0, sync_width, sync_height, 1 };
    const DkCopyBuf destination{ address, row_bytes, 0 };
    state.copy_barrier();
    dkCmdBufCopyImageToBuffer(cmd, &view, &rect, &destination, 0);
    state.pending_cpu_read = true;

    surface.sync_rect_only = rect_only;
    surface.writeback_partial = rect_only && clamp_sync;
    surface.synced_rect = DkScissor{ static_cast<uint32_t>(sync_x0), static_cast<uint32_t>(sync_y0), sync_width, sync_height };
    surface.need_post_surface_sync = is_repacked || !is_swizzle_identity;
#ifdef VITA3K_IDENTITY_MEMORY
    disarm_write_watch(surface, &context->mem);
#endif

    copy.location = surface.data.address() + static_cast<uint32_t>(sync_y0) * surface.stride_bytes + static_cast<uint32_t>(sync_x0) * guest_bpp;
    copy.source = bytes;
    copy.size = *copied_size;
    copy.rows = copied_rows;
    copy.cache_info = &surface;
    copy.generation = surface.generation;
    copy.sync_generation = surface.sync_generation;
    copy.partial = surface.writeback_partial;

    last_written_surface = nullptr;
    return &surface;
}

// on the wait thread, source is the first texel of the region
static void convert_synced_surface(const MemState &mem, ColorSurfaceCacheInfo *surface, const DkScissor &region, const uint8_t *source) {
    const uint32_t guest_bpp = gxm::bits_per_pixel(surface->format) / 8;
    const uint32_t pixel_stride = surface->stride_bytes / guest_bpp;
    uint8_t *pixels = surface->data.cast<uint8_t>().get(mem);
    if (!pixels)
        return;

    const uint32_t host_bpp = get_bytes_per_block(surface->texture.format);
    // the converters take the address of the first texel of the surface
    const size_t first_pixel = size_t(region.y) * pixel_stride + region.x;
    const uint8_t *const surface_texels = source - first_pixel * host_bpp;

    if (surface_is_repacked_float(*surface)) {
        pack_float_surface(pixels, surface_texels, *surface, region);
        return;
    }

    if (surface_is_repacked_u4u4u4u4(*surface)) {
        pack_rgba8_to_u4u4u4u4(pixels, surface_texels, pixel_stride, region, surface->swizzle);
        return;
    }

    if (format_need_additional_memory(surface->format)) {
        // special case, use a custom function (the context of another size or format is replaced)
        const bool is_swizzle_identity = surface->swizzle[0] == DkImageSwizzle_Red;
        const AVPixelFormat dst_fmt = is_swizzle_identity ? AV_PIX_FMT_RGB24 : AV_PIX_FMT_BGR24;
        surface->sws_context = sws_getCachedContext(surface->sws_context, region.width, region.height, AV_PIX_FMT_RGB0,
            region.width, region.height, dst_fmt, 0, nullptr, nullptr, nullptr);
        if (!surface->sws_context) {
            LOG_ERROR_ONCE("Could not convert a {}x{} 24-bit surface", region.width, region.height);
            return;
        }

        const uint8_t *const src[4] = { source };
        uint8_t *const dst[4] = { pixels + first_pixel * 3 };
        const int src_stride[4] = { static_cast<int>(pixel_stride * 4) };
        const int dst_stride[4] = { static_cast<int>(pixel_stride * 3) };
        sws_scale(surface->sws_context, src, src_stride, 0, region.height, dst, dst_stride);
        return;
    }

    // same texels, other channel order
    const bool swap_10_bit = surface_needs_10_bit_swap(*surface);
    for (uint32_t row = 0; row < region.height; ++row) {
        auto *row_pixels = pixels + size_t(region.y + row) * surface->stride_bytes + size_t(region.x) * guest_bpp;
        memcpy(row_pixels, source + size_t(row) * surface->stride_bytes, size_t(region.width) * guest_bpp);
        if (swap_10_bit) {
            auto *words = reinterpret_cast<uint32_t *>(row_pixels);
            for (uint32_t x = 0; x < region.width; ++x) {
                const uint32_t word = words[x];
                words[x] = (word & 0xC00FFC00U) | ((word & 0x3FFU) << 20) | ((word >> 20) & 0x3FFU);
            }
            continue;
        }
        switch (get_first_component_bits(surface->texture.format)) {
        case 8:
            swizzle_text_T<uint8_t>(row_pixels, region.width, surface);
            break;
        case 16:
            swizzle_text_T<uint16_t>(reinterpret_cast<uint16_t *>(row_pixels), region.width, surface);
            break;
        case 32:
            swizzle_text_T<uint32_t>(reinterpret_cast<uint32_t *>(row_pixels), region.width, surface);
            break;
        }
    }
}

// page by page, as the rows can cross into another mapping
static void copy_readback_to_guest(const MemState &mem, Address address, const uint8_t *source, uint32_t size, const renderer::texture::ReadbackRows &rows) {
    const uint32_t row_count = rows.count ? rows.count : 1;
    const uint32_t row_stride = rows.count ? rows.stride : size;
    const uint32_t row_bytes = rows.count ? rows.row_bytes : size;
    for (uint32_t row = 0; row < row_count; ++row) {
        const uint32_t row_offset = row * row_stride;
        uint32_t copied = 0;
        while (copied < row_bytes) {
            const Address destination = address + row_offset + copied;
            const uint32_t bytes = std::min<uint32_t>(row_bytes - copied, KiB(4) - destination % KiB(4));
            memcpy(Ptr<uint8_t>(destination).get(mem), source + row_offset + copied, bytes);
            copied += bytes;
        }
    }
}

void DKSurfaceCache::perform_buffer_surface_sync(const MemState &mem, const BufferSyncRequest &request) {
    const std::lock_guard<std::mutex> lock(post_sync_mutex);
    if (request.cache_info && request.cache_info->generation != request.generation)
        return;

    const auto span = request.rows.count ? request.rows.span_size() : std::optional<uint32_t>(request.size);
    if (!span || *span != request.size || !is_valid_addr_range_size(mem, request.location, request.size)) {
        LOG_ERROR("Invalid surface readback range");
        return;
    }
    // drop the stale cache lines
    armDCacheFlush(const_cast<uint8_t *>(request.source), request.size);
    copy_readback_to_guest(mem, request.location, request.source, request.size, request.rows);

    if (request.cache_info && request.cache_info->sync_generation == request.sync_generation) {
        ColorSurfaceCacheInfo &surface = *request.cache_info;
        surface.synced_hash_valid = !request.partial;
        if (surface.synced_hash_valid)
            surface.synced_hash = hash_synced_surface(mem, surface);
    }
}

void DKSurfaceCache::perform_post_surface_sync(const MemState &mem, const PostSurfaceSyncRequest &request) {
    const std::lock_guard<std::mutex> lock(post_sync_mutex);
    ColorSurfaceCacheInfo &surface = *request.cache_info;
    if (surface.generation != request.generation)
        return;

    // drop the stale cache lines
    armDCacheFlush(const_cast<uint8_t *>(request.source), request.source_size);
    convert_synced_surface(mem, &surface, request.rect, request.source);
    if (surface.sync_generation == request.sync_generation) {
        surface.synced_hash_valid = !request.partial;
        if (surface.synced_hash_valid)
            surface.synced_hash = hash_synced_surface(mem, surface);
    }
}

bool DKSurfaceCache::read_back_now(const uint8_t *bytes, uint32_t size) {
    state.pending_cpu_read = true;
    DkFence fence = state.submit();
    while (true) {
        if (!state.queue_usable())
            return false;
        const DkResult result = dkFenceWait(&fence, 100'000'000);
        if (result == DkResult_Success)
            break;
        if (result != DkResult_Timeout || state.render_abort.load(std::memory_order_relaxed))
            return false;
    }
    armDCacheFlush(const_cast<uint8_t *>(bytes), size);
    return true;
}

const uint8_t *DKSurfaceCache::prepare_color_transfer(const SceGxmTransferImage &source, const SceGxmTransferImage &destination, SceGxmTransferColorKeyMode key_mode) {
    const uint32_t transfer_bits = gxm::get_bits_per_pixel(source.format);
    const uint32_t transfer_bpp = (transfer_bits && (transfer_bits % 8) == 0) ? transfer_bits / 8 : 0;
    if (!state.disable_surface_sync || !transfer_bpp
        || destination.format != source.format || source.stride <= 0 || destination.stride <= 0
        || source.stride % transfer_bpp || destination.stride % transfer_bpp
        || !source.width || !source.height || !destination.width || !destination.height)
        return nullptr;

    auto &context = *static_cast<DKContext *>(state.context);
    if (context.is_recording)
        return nullptr;

    auto surface_pixel_bytes = [](const ColorSurfaceCacheInfo &s) -> uint32_t {
        if (s.format == SCE_GXM_COLOR_BASE_FORMAT_U8 && s.texture.format == DkImageFormat_R8_Unorm)
            return 1;
        if (s.format == SCE_GXM_COLOR_BASE_FORMAT_U8U8 && s.texture.format == DkImageFormat_RG8_Unorm)
            return 2;
        if (s.format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8 && is_rgba8(s.texture.format))
            return 4;
        return 0;
    };

    const uint64_t src_addr = source.address.address();
    const uint64_t src_rel_begin = uint64_t(source.y) * source.stride + uint64_t(source.x) * transfer_bpp;
    const uint64_t src_rel_size = uint64_t(source.height - 1) * source.stride + uint64_t(source.width) * transfer_bpp;
    auto it = color_address_lookup.upper_bound(source.address.address());
    ColorSurfaceCacheInfo *matched = nullptr;
    Address matched_addr = 0;
    uint32_t surface_bpp = 0;
    while (it != color_address_lookup.begin()) {
        --it;
        auto &cand = *it->second;
        if (uint64_t(it->first) + cand.total_bytes <= src_addr)
            continue;
        if (cand.tiling != SurfaceTiling::Linear)
            continue;
        const uint32_t bpp = surface_pixel_bytes(cand);
        if (!bpp || cand.stride_bytes < uint64_t(cand.original_width) * bpp)
            continue;
        const uint64_t delta = src_addr - it->first;
        const uint64_t row_bytes = uint64_t(cand.original_width) * bpp;
        if (cand.stride_bytes == uint32_t(source.stride)) {
            const uint64_t col_bytes = (delta % cand.stride_bytes) + uint64_t(source.x) * transfer_bpp;
            const uint64_t row = delta / cand.stride_bytes + source.y;
            if (col_bytes + uint64_t(source.width) * transfer_bpp <= row_bytes && row + source.height <= cand.original_height) {
                matched = &cand;
                matched_addr = it->first;
                surface_bpp = bpp;
                break;
            }
        } else if (cand.stride_bytes == row_bytes && delta + src_rel_begin + src_rel_size <= cand.total_bytes) {
            matched = &cand;
            matched_addr = it->first;
            surface_bpp = bpp;
            break;
        }
    }
    if (!matched)
        return nullptr;
    auto &surface = *matched;
    const uint64_t delta = src_addr - matched_addr;
    if (surface.dirty || surface.last_frame_rendered + MAX_FRAMES_RENDERING <= state.frame_timestamp)
        return nullptr;

    if ((uint64_t(destination.x) + destination.width) * transfer_bpp > uint32_t(destination.stride))
        return nullptr;
    const uint64_t dst_begin = uint64_t(destination.address.address()) + uint64_t(destination.y) * destination.stride + uint64_t(destination.x) * transfer_bpp;
    const uint64_t dst_size = uint64_t(destination.height - 1) * destination.stride + uint64_t(destination.width) * transfer_bpp;
    if (dst_begin + dst_size > 0x100000000ULL || !is_valid_addr_range_size(context.mem, Address(dst_begin), dst_size))
        return nullptr;
    for (const auto &[address, cached] : color_address_lookup) {
        if (uint64_t(address) >= dst_begin + dst_size || uint64_t(address) + cached->total_bytes <= dst_begin)
            continue;
        // Partial overwrites need to preserve the destination's other GPU pixels.
        if (key_mode != SCE_GXM_TRANSFER_COLORKEY_NONE || uint64_t(destination.width) * transfer_bpp != uint32_t(destination.stride)
            || !renderer::texture::readback_range_fits(dst_begin, dst_size, address, cached->total_bytes))
            return nullptr;
    }

    if (transfer_source_image != &surface.texture || transfer_source_scene != context.scene_timestamp
        || transfer_source_address != matched_addr) {
        const uint64_t size = uint64_t(surface.original_width) * surface.original_height * surface_bpp;
        const uint64_t padded_size = uint64_t(surface.stride_bytes) * surface.original_height;
        if (!size || padded_size > 64ULL * 1024 * 1024 || size > state.rings[RING_READBACK].size() / 2)
            return nullptr;
        transfer_source_image = nullptr;

        const DkCmdBuf cmd = state.cmd;
        const Image *image = &surface.texture;
        if (surface.texture.width != surface.original_width || surface.texture.height != surface.original_height) {
            // the game reads it at its own size
            Image &native = surface.blit_image;
            if (native && (native.format != surface.texture.format || native.width != surface.original_width || native.height != surface.original_height))
                state.destroy_image(native);
            if (!can_blit(surface.texture.format)
                || (!native && !state.create_image(native, surface.texture.format, surface.original_width, surface.original_height, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)))
                return nullptr;
            const DkImageView src_view = surface.texture.view();
            const DkImageView dst_view = native.view();
            const DkImageRect src_rect{ 0, 0, 0, surface.texture.width, surface.texture.height, 1 };
            const DkImageRect dst_rect{ 0, 0, 0, surface.original_width, surface.original_height, 1 };
            state.blit_barrier();
            dkCmdBufBlitImage(cmd, &src_view, &src_rect, &dst_view, &dst_rect, DkBlitFlag_FilterNearest, 0);
            image = &native;
        }

        DkGpuAddr address;
        const uint8_t *const bytes = state.rings[RING_READBACK].allocate(static_cast<uint32_t>(size), address);
        if (!bytes)
            return nullptr;
        const DkImageView view = image->view();
        const DkImageRect rect{ 0, 0, 0, surface.original_width, surface.original_height, 1 };
        const DkCopyBuf copy{ address, 0, 0 };
        state.copy_barrier();
        dkCmdBufCopyImageToBuffer(cmd, &view, &rect, &copy, 0);
        if (!read_back_now(bytes, static_cast<uint32_t>(size)))
            return nullptr;

        transfer_pixels.resize((padded_size + 3) / 4);
        for (uint32_t y = 0; y < surface.original_height; ++y) {
            auto *dst = reinterpret_cast<uint8_t *>(transfer_pixels.data()) + size_t(y) * surface.stride_bytes;
            const auto *src = bytes + size_t(y) * surface.original_width * surface_bpp;
            memcpy(dst, src, size_t(surface.original_width) * surface_bpp);
            if (surface_bpp == 4 || (surface_bpp == 2 && surface.swizzle[0] != DkImageSwizzle_Red))
                swizzle_text_T<uint8_t>(dst, surface.original_width, &surface);
        }
        transfer_source_image = &surface.texture;
        transfer_source_scene = context.scene_timestamp;
        transfer_source_address = matched_addr;
    }
    for (auto &[address, cached] : color_address_lookup) {
        if (uint64_t(address) < dst_begin + dst_size && uint64_t(address) + cached->total_bytes > dst_begin)
            cached->dirty = true;
    }
    return reinterpret_cast<const uint8_t *>(transfer_pixels.data()) + delta;
}

uint32_t DKSurfaceCache::sourcing_color_surface_for_presentation(Ptr<const void> address, uint32_t pitch, Viewport &viewport) {
    // get closest surface with an address below address
    auto ite = color_address_lookup.upper_bound(address.address());
    if (ite == color_address_lookup.begin())
        return BLANK_IMAGE_SLOT;
    --ite;

    ColorSurfaceCacheInfo &info = *ite->second;
    if (info.data.address() + info.total_bytes <= address.address())
        // they do not overlap
        return BLANK_IMAGE_SLOT;

    // the CPU wrote the picture since it was last rendered, which was long enough ago to be in guest memory
    if ((info.dirty || info.last_frame_cpu_written > info.last_frame_rendered) && info.last_frame_rendered + 2 <= state.frame_timestamp)
        return BLANK_IMAGE_SLOT;

    if (info.stride_bytes != pitch * 4)
        return BLANK_IMAGE_SLOT;

    // In assumption the format is RGBA8
    const size_t data_delta = address.address() - ite->first;
    if ((data_delta % (pitch * 4)) != 0)
        return BLANK_IMAGE_SLOT;

    uint32_t limited_height = viewport.height;
    const uint32_t start_sourced_line = static_cast<uint32_t>((data_delta / (pitch * 4)) * state.res_multiplier);
    if ((start_sourced_line + viewport.height) > info.height) {
        // Sometimes the surface is just missing a little bit of lines
        if (start_sourced_line < info.height) {
            // Just limit the height and display it
            limited_height = info.height - start_sourced_line;
        } else {
            LOG_ERROR("Trying to present non-existent segment in cached color surface!");
            return BLANK_IMAGE_SLOT;
        }
    }

    // Compute position in texture
    viewport.offset_x = 0;
    viewport.offset_y = start_sourced_line;
    viewport.width = std::min(viewport.width, static_cast<uint32_t>(info.width));
    viewport.height = limited_height;
    viewport.texture_width = info.width;
    viewport.texture_height = info.height;

    if (info.swizzle == rgba_mapping && info.texture.format == DkImageFormat_RGBA8_Unorm)
        return info.texture.slot;

    // the right swizzle and without gamma correction
    const DkImageFormat format = is_rgba8(info.texture.format) ? DkImageFormat_RGBA8_Unorm : info.texture.format;
    return retrieve_alternate_view(info, format, color_to_texture_swizzle(info.swizzle, rgba_mapping));
}

} // namespace renderer::deko3d
