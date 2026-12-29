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

#include <renderer/color_store.h>
#include <renderer/functions.h>
#include <renderer/surface_layout.h>
#include <renderer/surface_tracking.h>
#include <renderer/texture/guest_surface.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <util/align.h>
#include <util/change_hash.h>
#include <util/log.h>

#include <algorithm>
#include <bit>
#include <cmath>

namespace renderer::deko3d {

// surfaces drawn at least this often are not checked for guest writes
constexpr uint64_t FRAMES_BETWEEN_DRAWS = 4;
// surfaces the game also writes itself are small tables
constexpr uint32_t MAX_COMPARED_SIZE = MiB(1);

static bool is_rgba8(DkImageFormat format) {
    return format == DkImageFormat_RGBA8_Unorm || format == DkImageFormat_RGBA8_Unorm_sRGB;
}

static uint64_t hash_synced_surface(const MemState &mem, const ColorSurfaceCacheInfo &info) {
    const uint8_t *bytes = info.data.cast<const uint8_t>().get(mem);
    if (!bytes || info.total_bytes == 0)
        return 0;
    return change_hash(bytes, info.total_bytes);
}

DKSurfaceCache::DKSurfaceCache(DKState &state)
    : state(state) {
    color_surface_queue.init(max_surfaces_allowed + max_small_surfaces);
    ds_surface_queue.init(max_surfaces_allowed);
}

void DKSurfaceCache::release_slot(uint32_t slot) {
    if (slot == BLANK_IMAGE_SLOT)
        return;
    state.defer([&state = this->state, slot]() {
        state.free_image_slot(slot);
    });
}

void DKSurfaceCache::clear_color_image(const Image &image) {
    const DkCmdBuf cmd = state.pre_cmd;
    state.pre_draw_barrier();
    const DkImageView view = image.view();
    dkCmdBufBindRenderTarget(cmd, &view, nullptr);
    const DkScissor whole{ 0, 0, image.width, image.height };
    dkCmdBufSetScissors(cmd, 0, &whole, 1);
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 0.0f);
}

void DKState::bind_word_copy(const Image &destination, const uint32_t mip, const DkShader &fragment) {
    const DkCmdBuf cmd = pre_cmd;
    const uint32_t width = destination.width >> mip;
    const uint32_t height = destination.height >> mip;
    DkImageView view = destination.view();
    view.format = DkImageFormat_R32_Uint;
    view.mipLevelOffset = static_cast<uint8_t>(mip);
    view.mipLevelCount = 1;
    dkCmdBufBindRenderTarget(cmd, &view, nullptr);
    const DkViewport viewport{ 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f };
    dkCmdBufSetViewports(cmd, 0, &viewport, 1);
    const DkViewportSwizzle swizzle{ DkSwizzle_PositiveX, DkSwizzle_PositiveY, DkSwizzle_PositiveZ, DkSwizzle_PositiveW };
    dkCmdBufSetViewportSwizzles(cmd, 0, &swizzle, 1);
    const DkScissor whole{ 0, 0, width, height };
    dkCmdBufSetScissors(cmd, 0, &whole, 1);

    DkRasterizerState rasterizer;
    dkRasterizerStateDefaults(&rasterizer);
    rasterizer.cullMode = DkFace_None;
    dkCmdBufBindRasterizerState(cmd, &rasterizer);
    DkColorState color;
    dkColorStateDefaults(&color);
    dkCmdBufBindColorState(cmd, &color);
    DkColorWriteState color_write;
    dkColorWriteStateDefaults(&color_write);
    dkCmdBufBindColorWriteState(cmd, &color_write);
    DkDepthStencilState depth_stencil;
    dkDepthStencilStateDefaults(&depth_stencil);
    depth_stencil.depthTestEnable = false;
    depth_stencil.depthWriteEnable = false;
    depth_stencil.stencilTestEnable = false;
    dkCmdBufBindDepthStencilState(cmd, &depth_stencil);
    dkCmdBufBindVtxAttribState(cmd, nullptr, 0);

    const DkShader *const shaders[2] = { &shader_cache.word_copy_vertex.handle, &fragment };
    dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, 2);
    dkCmdBufSetClipDistances(cmd, 0, 0);
}

void DKSurfaceCache::copy_word(ColorSurfaceCacheInfo &info, const Image &destination, const uint32_t word) {
    const DkCmdBuf cmd = state.pre_cmd;
    const uint32_t source_slot = retrieve_alternate_view(info, DkImageFormat_RG32_Uint, rgba_mapping);
    state.pre_draw_barrier();
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
    state.bind_word_copy(destination, 0, state.shader_cache.word_copy_fragment[word].handle);
    const DkResHandle source = dkMakeTextureHandle(source_slot, NEAREST_SAMPLER_SLOT);
    dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, &source, 1);
    dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
}

void DKSurfaceCache::clear_depth_stencil_image(const Image &image) {
    const DkCmdBuf cmd = state.pre_cmd;
    state.pre_draw_barrier();
    const DkImageView view = image.view();
    const DkImageView *const no_color[1] = { nullptr };
    dkCmdBufBindRenderTargets(cmd, no_color, 0, &view);
    const DkScissor whole{ 0, 0, image.width, image.height };
    dkCmdBufSetScissors(cmd, 0, &whole, 1);
    dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, 0xFF, 0, 0xFF);
    dkCmdBufClearDepthStencil(cmd, true, 1.0f, 0xFF, 0);
}

// 0 if the image cannot be filled from guest memory
static uint32_t guest_content_size(const MemState &mem, const ColorSurfaceCacheInfo &info) {
    // old memory read as floats can be anything
    if (info.format != SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8 || info.tiling == SurfaceTiling::Swizzled)
        return 0;
    // the last row of tiles is whole
    const uint32_t rows = info.tiling == SurfaceTiling::Tiled ? align<uint32_t>(info.original_height, renderer::texture::SURFACE_TILE_SIZE) : info.original_height;
    const uint32_t size = info.stride_bytes * rows;
    return is_valid_addr_range_size(mem, info.data.address(), size) ? size : 0;
}

static renderer::texture::PackedColorOrder memory_order(const Swizzle &swizzle) {
    switch (swizzle[0]) {
    case DkImageSwizzle_Blue: return renderer::texture::PackedColorOrder::ARGB;
    case DkImageSwizzle_Alpha: return renderer::texture::PackedColorOrder::RGBA;
    case DkImageSwizzle_Green: return renderer::texture::PackedColorOrder::BGRA;
    default: return renderer::texture::PackedColorOrder::ABGR;
    }
}

bool DKSurfaceCache::load_guest_content(const MemState &mem, ColorSurfaceCacheInfo &info, DkScissor region) {
    const uint32_t right = std::min<uint32_t>(align(region.x + region.width, 4), info.original_width);
    const uint32_t bottom = std::min<uint32_t>(align(region.y + region.height, 4), info.original_height);
    // multiples of 4 are whole texels at every resolution
    region.x &= ~3U;
    region.y &= ~3U;
    if (right <= region.x || bottom <= region.y)
        return false;
    region.width = right - region.x;
    region.height = bottom - region.y;

    // it is stretched without a filter: each texel can be a number
    const bool is_scaled = info.width != info.original_width || info.height != info.original_height;
    Image native;
    if (is_scaled && !state.create_image(native, info.texture.format, info.original_width, info.original_height, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine))
        return false;
    const DkImageView view = info.texture.view();
    const DkImageView native_view = is_scaled ? native.view() : view;

    const uint8_t *const pixels = info.data.cast<const uint8_t>().get(mem);
    const uint32_t row_bytes = region.width * sizeof(uint32_t);
    // large surfaces are uploaded in parts
    const uint32_t rows_at_once = std::max<uint32_t>(MiB(4) / row_bytes, 1);
    bool is_loaded = true;
    for (uint32_t top = region.y; top < bottom && is_loaded; top += rows_at_once) {
        const uint32_t rows = std::min(rows_at_once, bottom - top);
        DkGpuAddr address;
        uint8_t *const staging = state.rings[RING_STAGING].allocate(row_bytes * rows, address);
        is_loaded = staging != nullptr;
        if (!is_loaded)
            break;
        renderer::texture::read_rgba8_surface(staging, pixels, info.stride_bytes, info.tiling == SurfaceTiling::Tiled, memory_order(info.swizzle), region.x, top, region.width, rows);
        const DkCopyBuf source{ address, row_bytes, 0 };
        const DkImageRect rect{ region.x, top, 0, region.width, rows, 1 };
        state.pre_copy_barrier();
        dkCmdBufCopyBufferToImage(state.pre_cmd, &source, &native_view, &rect, 0);
    }

    if (is_scaled) {
        if (is_loaded) {
            const auto scaled = [&](uint32_t position, uint32_t limit) { return std::min(static_cast<uint32_t>(position * state.res_multiplier), limit); };
            const uint32_t left = scaled(region.x, info.width);
            const uint32_t top = scaled(region.y, info.height);
            const DkImageRect rect{ region.x, region.y, 0, region.width, region.height, 1 };
            const DkImageRect scaled_rect{ left, top, 0, scaled(right, info.width) - left, scaled(bottom, info.height) - top, 1 };
            state.pre_blit_barrier();
            dkCmdBufBlitImage(state.pre_cmd, &native_view, &rect, &view, &scaled_rect, DkBlitFlag_FilterNearest, 0);
        }
        state.destroy_image(native);
    }
    return is_loaded;
}

bool DKSurfaceCache::update_guest_content(const MemState &mem, ColorSurfaceCacheInfo &info, const bool watch_triggered) {
    // with active full surface sync, guest writes are found with a hash
    if (!watch_triggered
        && ((!state.disable_surface_sync && info.need_surface_sync && !info.writeback_partial)
            || info.guest_content_frame == state.frame_timestamp
            || info.last_frame_rendered + FRAMES_BETWEEN_DRAWS >= state.frame_timestamp))
        return false;
    info.guest_content_frame = state.frame_timestamp;
    const uint32_t size = guest_content_size(mem, info);
    if (size == 0 || size > MAX_COMPARED_SIZE)
        return false;

    const uint8_t *const bytes = info.data.cast<const uint8_t>().get(mem);
    std::vector<uint8_t> &known = info.guest_content;
    if (known.size() != size) {
        known.assign(bytes, bytes + size);
        if (!watch_triggered)
            return false;
        if (!load_guest_content(mem, info, { 0, 0, info.original_width, info.original_height }))
            return false;
    } else if (memcmp(known.data(), bytes, size) == 0) {
        if (!watch_triggered)
            return false;
        // The CPU wrote identical bytes (for example memset(0) over guest RAM
        // that was still all zeros while surface sync was disabled).
        if (!load_guest_content(mem, info, { 0, 0, info.original_width, info.original_height }))
            return false;
    } else {
        // only load what the game wrote, the rest was drawn since
        uint32_t left = info.original_width;
        uint32_t right = 0;
        uint32_t top = info.original_height;
        uint32_t bottom = 0;
        const bool tiled = info.tiling == SurfaceTiling::Tiled;
        const uint32_t step = tiled ? renderer::texture::SURFACE_TILE_SIZE : 1;
        for (uint32_t y = 0; y < info.original_height; y += step) {
            const uint8_t *const before = known.data() + y * info.stride_bytes;
            const uint8_t *const after = bytes + y * info.stride_bytes;
            if (memcmp(before, after, info.stride_bytes * step) == 0)
                continue;
            uint32_t first = 0;
            uint32_t last = info.original_width;
            if (!tiled) {
                const auto differs = [&](uint32_t x) { return memcmp(before + x * sizeof(uint32_t), after + x * sizeof(uint32_t), sizeof(uint32_t)) != 0; };
                while (first < last && !differs(first))
                    first++;
                while (last > first && !differs(last - 1))
                    last--;
                // only the padding after the row
                if (first == last)
                    continue;
            }
            left = std::min(left, first);
            right = std::max(right, last);
            top = std::min(top, y);
            bottom = y + step;
        }
        known.assign(bytes, bytes + size);
        if (left >= right || !load_guest_content(mem, info, { left, top, right - left, std::min<uint32_t>(bottom, info.original_height) - top }))
            return false;
    }
    for (CastedTexture &casted : info.casted_textures)
        casted.scene_timestamp = 0;
    info.gpu_read_scene = 0;
    info.gpu_read_draw = 0;
    return true;
}

#ifdef VITA3K_IDENTITY_MEMORY
void DKSurfaceCache::arm_write_watch(MemState &mem, ColorSurfaceCacheInfo &info) {
    if (!write_watch_enabled || info.write_watch_armed || !info.data)
        return;
    // Active full surface sync writes back on the wait thread and tracks CPU writes via synced_hash.
    if (!state.disable_surface_sync && info.need_surface_sync && !info.writeback_partial)
        return;
    if (info.consecutive_write_watch_hits >= 3 && info.last_write_watch_frame + FRAMES_BETWEEN_DRAWS >= state.frame_timestamp)
        return;
    const uint32_t size = guest_content_size(mem, info);
    if (size == 0 || size > MAX_COMPARED_SIZE)
        return;
    const Address surf_start = info.data.address();
    const Address surf_end = surf_start + size;
    const Address addr_start = align(surf_start, mem.host_page_size);
    const Address addr_end = align_down(surf_end, mem.host_page_size);
    if (addr_end <= addr_start)
        return;

    if (!info.write_watch)
        info.write_watch = std::make_shared<SurfaceWriteWatch>();
    const uint64_t gen = ++info.write_watch_gen;
    info.write_watch->active_generation.store(gen, std::memory_order_release);
    info.write_watch_start = addr_start;
    info.write_watch_end = addr_end;
    info.write_watch_armed = true;
    info.write_watch_covers_all = (addr_start == surf_start && addr_end == surf_end);

    add_protect(mem, addr_start, addr_end - addr_start, MemPerm::ReadOnly,
        [watch = info.write_watch, gen, addr_start, addr_end](Address vaddr, bool write) {
            if (watch->active_generation.load(std::memory_order_acquire) == gen) {
                watch->lifted_generation.store(gen, std::memory_order_release);
                if (write && vaddr >= addr_start && vaddr < addr_end)
                    watch->written_generation.store(gen, std::memory_order_release);
            }
            return true;
        },
        {}, &info.write_watch_id);
}

bool DKSurfaceCache::consume_write_watch(ColorSurfaceCacheInfo &info) {
    if (!info.write_watch_armed || !info.write_watch)
        return false;
    if (info.write_watch->written_generation.load(std::memory_order_acquire) == info.write_watch_gen) {
        info.write_watch->active_generation.store(0, std::memory_order_release);
        info.write_watch_armed = false;
        info.write_watch_covers_all = false;
        info.write_watch_id = 0;
        if (info.last_write_watch_frame != 0 && state.frame_timestamp <= info.last_write_watch_frame + 1) {
            if (info.consecutive_write_watch_hits < 255)
                info.consecutive_write_watch_hits++;
        } else {
            info.consecutive_write_watch_hits = 1;
        }
        info.last_write_watch_frame = state.frame_timestamp;
        return true;
    }
    if (info.write_watch->lifted_generation.load(std::memory_order_acquire) == info.write_watch_gen) {
        // A write to another address inside a merged protection segment lifted our pages.
        info.write_watch->active_generation.store(0, std::memory_order_release);
        info.write_watch_armed = false;
        info.write_watch_covers_all = false;
        info.write_watch_id = 0;
    }
    return false;
}

void DKSurfaceCache::disarm_write_watch(ColorSurfaceCacheInfo &info, MemState *mem) {
    if (info.write_watch)
        info.write_watch->active_generation.store(0, std::memory_order_release);
    const bool was_armed = info.write_watch_armed;
    const Address start = info.write_watch_start;
    const Address end = info.write_watch_end;
    const uint64_t id = info.write_watch_id;
    info.write_watch_armed = false;
    info.write_watch_covers_all = false;
    info.write_watch_start = 0;
    info.write_watch_end = 0;
    info.write_watch_id = 0;
    if (was_armed && end > start) {
        if (mem)
            prepare_guest_write(*mem, start, end - start);
        else if (state.mem && id != 0)
            remove_protect_by_id(*state.mem, start, id);
    }
}
#endif

bool DKSurfaceCache::check_synced_surface_dirty(const MemState &mem, ColorSurfaceCacheInfo &info, const uint64_t scene_timestamp) {
    if (info.dirty)
        return true;
    if (info.hash_checked_scene == scene_timestamp)
        return false;

    const auto get_synced_hash = [&]() {
        const std::lock_guard<std::mutex> lock(post_sync_mutex);
        return info.synced_hash_valid ? std::optional(info.synced_hash) : std::nullopt;
    };
    const std::optional<uint64_t> synced_hash = get_synced_hash();
    if (synced_hash) {
        info.hash_checked_scene = scene_timestamp;
        // the completion thread can have begun to write the surface back again
        if (hash_synced_surface(mem, info) != *synced_hash && get_synced_hash() == synced_hash)
            info.dirty = true;
    }
    return info.dirty;
}

void DKSurfaceCache::destroy_surface(ColorSurfaceCacheInfo &info) {
#ifdef VITA3K_IDENTITY_MEMORY
    disarm_write_watch(info);
    info.last_write_watch_frame = 0;
    info.consecutive_write_watch_hits = 0;
#endif
    {
        const std::lock_guard<std::mutex> lock(post_sync_mutex);
        info.generation++;
        info.sync_generation++;
        info.synced_hash_valid = false;
    }
    info.hash_checked_scene = 0;

    for (auto &casted : info.casted_textures) {
        release_slot(casted.alt_gamma_slot);
        state.destroy_image(casted.raw_copy_image);
        state.destroy_image(casted.texture);
    }
    info.casted_textures.clear();
    info.guest_content = {};

    state.destroy_image(info.blit_image);
    if (info.gpu_read_buffer) {
        Block old_buffer = info.gpu_read_buffer;
        info.gpu_read_buffer = {};
        state.defer([old_buffer]() mutable { old_buffer.destroy(); });
    }
    info.gpu_read_scene = 0;
    info.gpu_read_draw = 0;
    for (const auto &alternate : info.alternate_views)
        release_slot(alternate.slot);
    info.alternate_views.clear();

    if (transfer_source_image == &info.texture)
        transfer_source_image = nullptr;
    state.destroy_image(info.texture);
}

void DKSurfaceCache::destroy_surface(DepthStencilSurfaceCacheInfo &info) {
    if (pending_ds_scene == &info)
        pending_ds_scene = nullptr;

    for (auto &read_only : info.read_surfaces) {
        for (const DepthStencilView &view : read_only.views)
            release_slot(view.slot);
        state.destroy_image(read_only.image);
    }
    info.read_surfaces.clear();

    for (const DepthStencilView &view : info.views)
        release_slot(view.slot);
    info.views.clear();

    state.destroy_image(info.texture);
}

void DKSurfaceCache::cleanup() {
    // the GPU is idle and the tables go away with the images
    const auto free_image = [&](Image &image) {
        if (image)
            state.image_heap.free(image.memory);
        image = {};
    };

    for (auto &item : color_surface_queue.items) {
        auto &info = item.content;
#ifdef VITA3K_IDENTITY_MEMORY
        disarm_write_watch(info);
        info.last_write_watch_frame = 0;
        info.consecutive_write_watch_hits = 0;
#endif
        {
            const std::lock_guard<std::mutex> lock(post_sync_mutex);
            info.generation++;
        }
        for (auto &casted : info.casted_textures) {
            free_image(casted.raw_copy_image);
            free_image(casted.texture);
        }
        info.casted_textures.clear();
        info.alternate_views.clear();
        free_image(info.blit_image);
        info.gpu_read_buffer.destroy();
        info.gpu_read_scene = 0;
        info.gpu_read_draw = 0;
        free_image(info.texture);
    }

    for (auto &item : ds_surface_queue.items) {
        auto &info = item.content;
        for (auto &read_surface : info.read_surfaces)
            free_image(read_surface.image);
        info.read_surfaces.clear();
        info.views.clear();
        free_image(info.texture);
    }

    for (auto &cube : cube_surfaces)
        free_image(cube.texture);
    cube_surfaces.clear();

    typeless_buffer.destroy();
    color_address_lookup.clear();
    phase_view_surfaces.clear();
    depth_address_lookup.clear();
    stencil_address_lookup.clear();
    transfer_pixels.clear();
    transfer_source_image = nullptr;
    transfer_source_scene = ~0ULL;
    transfer_source_address = 0;
    target = nullptr;
    last_written_surface = nullptr;
    pending_ds_scene = nullptr;
}

void DKSurfaceCache::update_rendered_extent(ColorSurfaceCacheInfo &surface) {
    auto *context = static_cast<DKContext *>(state.context);
    if (!context->render_target || state.res_multiplier <= 0.0f)
        return;

    const uint32_t width = std::min<uint32_t>(surface.original_width,
        static_cast<uint32_t>(std::lround(context->render_target->width / state.res_multiplier)));
    const uint32_t height = std::min<uint32_t>(surface.original_height,
        static_cast<uint32_t>(std::lround(context->render_target->height / state.res_multiplier)));
    surface.rendered_w = std::max<uint16_t>(surface.rendered_w, static_cast<uint16_t>(width));
    surface.rendered_h = std::max<uint16_t>(surface.rendered_h, static_cast<uint16_t>(height));
}

void DKSurfaceCache::note_scene_draw_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (!last_written_surface || x1 <= x0 || y1 <= y0 || state.res_multiplier <= 0.0f)
        return;

    constexpr float tile_size = 32.0f;
    const float scale = state.res_multiplier * tile_size;
    int32_t ux0 = static_cast<int32_t>(std::floor(x0 / scale)) * 32;
    int32_t uy0 = static_cast<int32_t>(std::floor(y0 / scale)) * 32;
    int32_t ux1 = static_cast<int32_t>(std::ceil(x1 / scale)) * 32;
    int32_t uy1 = static_cast<int32_t>(std::ceil(y1 / scale)) * 32;

    const auto width = static_cast<int32_t>(last_written_surface->original_width);
    const auto height = static_cast<int32_t>(last_written_surface->original_height);
    ux0 = std::clamp(ux0, 0, width);
    uy0 = std::clamp(uy0, 0, height);
    ux1 = std::clamp(ux1, 0, width);
    uy1 = std::clamp(uy1, 0, height);
    if (ux1 <= ux0 || uy1 <= uy0)
        return;

    last_written_surface->written_x0 = std::min(last_written_surface->written_x0, ux0);
    last_written_surface->written_y0 = std::min(last_written_surface->written_y0, uy0);
    last_written_surface->written_x1 = std::max(last_written_surface->written_x1, ux1);
    last_written_surface->written_y1 = std::max(last_written_surface->written_y1, uy1);
}

uint32_t DKSurfaceCache::retrieve_alternate_view(ColorSurfaceCacheInfo &info, DkImageFormat format, const Swizzle &mapping) {
    for (const auto &alternate : info.alternate_views) {
        if (alternate.format == format && alternate.mapping == mapping)
            return alternate.slot;
    }

    DkImageView view = info.texture.view();
    view.format = format;
    std::copy(mapping.begin(), mapping.end(), view.swizzle);
    const uint32_t slot = state.allocate_image_slot(view);
    if (slot != BLANK_IMAGE_SLOT)
        info.alternate_views.push_back({ slot, format, mapping });
    return slot;
}

SurfaceRetrieveResult DKSurfaceCache::retrieve_color_surface_for_framebuffer(MemState &mem, SceGxmColorSurface *color) {
    // Create the key to access the cache struct
    const uint32_t address = color->data.address();

    const uint32_t original_width = color->width;
    const uint32_t original_height = color->height;

    const uint32_t width = static_cast<uint32_t>(original_width * state.res_multiplier);
    const uint32_t height = static_cast<uint32_t>(original_height * state.res_multiplier);

    bool overlap = true;

    // Of course, this works under the assumption that range must be unique :D
    auto ite = color_address_lookup.upper_bound(address);
    if (ite == color_address_lookup.begin())
        // no match
        overlap = false;
    else
        --ite;
    // ite is now the first item with an address lower or equal to key

    overlap = (overlap && (ite->first + ite->second->total_bytes) > address);

    const SceGxmColorBaseFormat base_format = gxm::get_base_format(color->colorFormat);
    DkImageFormat dk_format = color::translate_surface_format(color->colorFormat);
    if (dk_format == DkImageFormat_None)
        dk_format = DkImageFormat_RGBA8_Unorm;

    SurfaceTiling tiling;
    if (color->surfaceType == SCE_GXM_COLOR_SURFACE_LINEAR)
        tiling = SurfaceTiling::Linear;
    else if (color->surfaceType == SCE_GXM_COLOR_SURFACE_SWIZZLED)
        tiling = SurfaceTiling::Swizzled;
    else
        tiling = SurfaceTiling::Tiled;

    const bool is_srgb = color->gamma != 0;
    if (is_srgb) {
        if (dk_format == DkImageFormat_RGBA8_Unorm)
            dk_format = DkImageFormat_RGBA8_Unorm_sRGB;
        else
            LOG_WARN_ONCE("Trying to use gamma correction with a non-compatible format");
    }

    const uint32_t bytes_per_stride = color->strideInPixels * gxm::bits_per_pixel(base_format) / 8;
    const uint32_t total_surface_size = bytes_per_stride * original_height;

    DKContext *context = static_cast<DKContext *>(state.context);

    const uint64_t frame = state.frame_timestamp;
    if (last_drawn_frames.size() > 1024)
        std::erase_if(last_drawn_frames, [&](const auto &entry) { return entry.second + 3600 < frame; });
    uint64_t &last_drawn = last_drawn_frames[address];
    const bool drawn_recently = last_drawn != 0 && last_drawn + FRAMES_BETWEEN_DRAWS >= frame;
    last_drawn = frame;

    // the image as it is, or as its linear or sRGB sibling
    const auto view_of = [&](ColorSurfaceCacheInfo &info) {
        SurfaceRetrieveResult result{ &info.texture, dk_format, info.texture.slot };
        if (dk_format != info.texture.format)
            result.slot = retrieve_alternate_view(info, dk_format, rgba_mapping);
        if (info.raw_bits)
            result.raw_slot = retrieve_alternate_view(info, DkImageFormat_RGBA16_Uint, rgba_mapping);
        return result;
    };

    // the image that a larger one replaces
    Image old_image{};

    if (overlap) {
        ColorSurfaceCacheInfo &info = *ite->second;

        // There are four situations I think of:
        // 1. Different base address, lookup for write, in this case, if the cached surface range contains the given address, then
        // probably this cached surface has already been freed GPU-wise. So erase.
        // 2. Same base address, but width and height change to be larger, or format change if write. Remake a new one for both read and write situation.
        // 3. Out of cache range. In write case, create a new one, in read case, lul
        // 4. Read situation with smaller width and height, probably need to extract the needed region out.
        // 5. the surface is a gbuffer and we are currently trying to read the 2nd component, in this case key == ite->first + 4
        const bool addr_in_range_of_cache = ((address + total_surface_size) <= (ite->first + info.total_bytes + 4));
        const bool cache_probably_freed = (ite->first != address) && addr_in_range_of_cache;
        const bool surface_extent_changed = info.height < height || bytes_per_stride != info.stride_bytes || tiling != info.tiling;
        bool surface_stat_changed = false;

        if (ite->first == address)
            surface_stat_changed = surface_extent_changed || info.width < width || base_format != info.format
                || get_image_format(color->colorFormat) != get_image_format(info.guest_format);

        const bool invalidated = cache_probably_freed || surface_stat_changed || !addr_in_range_of_cache;
        if (invalidated) {
            // The first columns and rows can be at the same places in the image that replaces it
            if (ite->first == address && info.guest_format == color->colorFormat && info.tiling == tiling && tiling != SurfaceTiling::Swizzled
                && bytes_per_stride == info.stride_bytes && !info.dirty && transfer_source_image != &info.texture) {
                old_image = info.texture;
                info.texture = {};
            }
            destroy_surface(info);
            info.data = Ptr<void>(0);
            color_address_lookup.erase(ite);
            color_surface_queue.set_as_lru(&info);
        } else {
            color_surface_queue.set_as_mru(&info);
            info.bound_width = static_cast<uint16_t>(std::min<uint32_t>(original_width, info.original_width));
            info.bound_height = static_cast<uint16_t>(std::min<uint32_t>(original_height, info.original_height));
            update_rendered_extent(info);
            // The draws of the scene use its component order
            info.guest_format = color->colorFormat;
            info.swizzle = color::translate_swizzle(color->colorFormat);

            bool guest_modified = info.dirty;
            if (!guest_modified && (!drawn_recently || info.total_bytes <= MAX_COMPARED_SIZE))
                guest_modified = check_synced_surface_dirty(mem, info, context->scene_timestamp);

            {
                const std::lock_guard<std::mutex> lock(post_sync_mutex);
                info.sync_generation++;
                info.synced_hash_valid = false;
            }
            info.dirty = false;

            if (guest_modified) {
#ifdef VITA3K_IDENTITY_MEMORY
                (void)consume_write_watch(info);
#endif
                finish_writes_to(state, mem, info.data.address(), info.data.address() + info.total_bytes);
                const uint32_t guest_size = guest_content_size(mem, info);
                if (guest_size && load_guest_content(mem, info, { 0, 0, info.original_width, info.original_height })) {
                    if (guest_size <= MAX_COMPARED_SIZE) {
                        const uint8_t *const bytes = info.data.cast<const uint8_t>().get(mem);
                        info.guest_content.assign(bytes, bytes + guest_size);
                        info.guest_content_frame = state.frame_timestamp;
                    }
                    for (CastedTexture &casted : info.casted_textures)
                        casted.scene_timestamp = 0;
                    info.gpu_read_scene = 0;
                    info.gpu_read_draw = 0;
                }
            } else {
#ifdef VITA3K_IDENTITY_MEMORY
                const bool watch_hit = consume_write_watch(info);
                if (watch_hit || !info.write_watch_armed || !info.write_watch_covers_all)
                    update_guest_content(mem, info, watch_hit);
#else
                update_guest_content(mem, info);
#endif
            }
#ifdef VITA3K_IDENTITY_MEMORY
            if (!info.write_watch_armed && !drawn_recently)
                arm_write_watch(mem, info);
            else if (!info.write_watch_armed && info.last_write_watch_frame == state.frame_timestamp)
                arm_write_watch(mem, info);
#endif

            last_written_surface = &info;
            info.written_scene = context->scene_timestamp;

            info.last_frame_rendered = state.frame_timestamp;

            return view_of(info);
        }
    }

    // Small and large surfaces have their own number of slots, so that one kind never replaces the other
    const auto is_small = [](uint32_t w, uint32_t h, uint32_t bytes) {
        return w <= 256 && h <= 256 && bytes <= KiB(64);
    };
    ColorSurfaceCacheInfo *victim = color_surface_queue.get_lru();
    const bool is_added_small = is_small(width, height, total_surface_size);
    const uint32_t slots = is_added_small ? max_small_surfaces : max_surfaces_allowed;
    if (victim->texture || color_address_lookup.size() >= slots) {
        ColorSurfaceCacheInfo *unused = nullptr;
        ColorSurfaceCacheInfo *oldest = nullptr;
        uint32_t used = 0;
        // from the last one that was drawn to the oldest
        auto *item = color_surface_queue.head;
        do {
            auto &cached = item->content;
            if (!cached.texture) {
                unused = &cached;
            } else if (is_small(cached.width, cached.height, cached.total_bytes) == is_added_small) {
                used++;
                oldest = &cached;
            }
            item = item->next;
        } while (item != color_surface_queue.head);
        victim = used < slots && unused ? unused : oldest;
    }
    ColorSurfaceCacheInfo &info_added = *victim;
    if (info_added.texture)
        // deferred destruction of the existing surface
        destroy_surface(info_added);
    if (info_added.data)
        color_address_lookup.erase(info_added.data.address());

    color_surface_queue.set_as_mru(&info_added);
    info_added.last_frame_rendered = state.frame_timestamp;
    info_added.last_frame_cpu_written = 0;

    color_address_lookup[address] = &info_added;

    info_added.width = width;
    info_added.height = height;
    info_added.original_width = original_width;
    info_added.original_height = original_height;
    info_added.rendered_w = 0;
    info_added.rendered_h = 0;
    info_added.bound_width = static_cast<uint16_t>(original_width);
    info_added.bound_height = static_cast<uint16_t>(original_height);
    info_added.written_x0 = INT32_MAX;
    info_added.written_y0 = INT32_MAX;
    info_added.written_x1 = 0;
    info_added.written_y1 = 0;
    update_rendered_extent(info_added);
    info_added.stride_bytes = bytes_per_stride;
    info_added.data = color->data;
    info_added.total_bytes = total_surface_size;
    info_added.format = base_format;
    info_added.guest_format = color->colorFormat;
    info_added.tiling = tiling;
    // only remember the swizzle here, it will be useful if we get to present or sample from this image with a different swizzle
    info_added.swizzle = color::translate_swizzle(color->colorFormat);
    info_added.written_scene = context->scene_timestamp;
    info_added.gpu_read_scene = 0;
    info_added.gpu_read_draw = 0;
    const auto phase_view = phase_view_surfaces.find(address);
    info_added.has_phase_view = phase_view != phase_view_surfaces.end() && phase_view->second == base_format;
    info_added.raw_bits = false;
    info_added.dirty = false;
    {
        const std::lock_guard<std::mutex> lock(post_sync_mutex);
        info_added.sync_generation++;
        info_added.synced_hash_valid = false;
    }
    info_added.hash_checked_scene = 0;
    info_added.need_post_surface_sync = false;
    info_added.memory_read_seen = false;
    info_added.writeback_partial = false;
    info_added.sync_rect_only = false;
    info_added.next_partial_sync_frame = 0;
    // guest reads cannot be trapped, so linear surfaces are always written back
    info_added.need_surface_sync = color->surfaceType == SCE_GXM_COLOR_SURFACE_LINEAR;

    uint32_t flags = DkImageFlags_UsageRender;
    if (can_blit(dk_format))
        flags |= DkImageFlags_Usage2DEngine;
    Image &image = info_added.texture;
    if (state.create_image(image, dk_format, width, height, flags)) {
        image.slot = state.allocate_image_slot(image.view());
        // until it is drawn, it holds what the game wrote there or transparent black
        clear_color_image(image);
        const uint32_t guest_size = drawn_recently ? 0 : guest_content_size(mem, info_added);
        if (guest_size && load_guest_content(mem, info_added, { 0, 0, original_width, original_height })) {
            if (guest_size <= MAX_COMPARED_SIZE) {
                const uint8_t *const bytes = info_added.data.cast<const uint8_t>().get(mem);
                info_added.guest_content.assign(bytes, bytes + guest_size);
                info_added.guest_content_frame = state.frame_timestamp;
            }
        } else if (old_image && old_image.format == image.format) {
            const DkImageView old_view = old_image.view();
            const DkImageView view = image.view();
            const DkImageRect kept{ 0, 0, 0, std::min(old_image.width, image.width), std::min(old_image.height, image.height), 1 };
            state.pre_copy_barrier();
            dkCmdBufCopyImage(state.pre_cmd, &old_view, &kept, &view, &kept, 0);
        }
        state.destroy_image(old_image);
#ifdef VITA3K_IDENTITY_MEMORY
        if (!drawn_recently)
            arm_write_watch(mem, info_added);
#endif
    } else {
        // out of memory: the scene is drawn in the image of the render target, and lost
        state.destroy_image(old_image);
        color_address_lookup.erase(address);
        info_added.data = Ptr<void>(0);
        last_written_surface = nullptr;
        return get_target_color();
    }

    last_written_surface = &info_added;

    return view_of(info_added);
}

bool DKSurfaceCache::reserve_typeless_buffer(const uint32_t size) {
    if (typeless_buffer && typeless_buffer.size >= size)
        return true;
    if (typeless_buffer)
        state.defer([old_buffer = typeless_buffer]() mutable { old_buffer.destroy(); });
    typeless_buffer = {};
    return typeless_buffer.create(state.device, size, DkMemBlockFlags_GpuCached);
}

static DkImageFormat unsigned_sibling(DkImageFormat format) {
    switch (format) {
    case DkImageFormat_R8_Snorm: return DkImageFormat_R8_Unorm;
    case DkImageFormat_RG8_Snorm: return DkImageFormat_RG8_Unorm;
    case DkImageFormat_RGBA8_Snorm: return DkImageFormat_RGBA8_Unorm;
    case DkImageFormat_R16_Snorm: return DkImageFormat_R16_Unorm;
    case DkImageFormat_RG16_Snorm: return DkImageFormat_RG16_Unorm;
    case DkImageFormat_RGBA16_Snorm: return DkImageFormat_RGBA16_Unorm;
    case DkImageFormat_R8_Sint: return DkImageFormat_R8_Uint;
    case DkImageFormat_RG8_Sint: return DkImageFormat_RG8_Uint;
    case DkImageFormat_RGBA8_Sint: return DkImageFormat_RGBA8_Uint;
    default: return format;
    }
}

std::optional<TextureLookupResult> DKSurfaceCache::retrieve_color_surface_as_texture(const SceGxmTexture &texture, const SceGxmColorBaseFormat base_format, TextureViewport *texture_viewport, bool base_level_only, bool allow_raw_bits) {
    // Create the key to access the cache struct
    const uint32_t address = (texture.data_addr << 2);

    const uint32_t original_width = gxm::get_width(texture);
    const uint32_t original_height = gxm::get_height(texture);

    const uint32_t width = static_cast<uint32_t>(original_width * state.res_multiplier);
    const uint32_t height = static_cast<uint32_t>(original_height * state.res_multiplier);

    uint32_t stride_bytes = 0;
    SurfaceTiling tiling = SurfaceTiling::Swizzled;
    if (texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        stride_bytes = gxm::get_stride_in_bytes(texture);
        tiling = SurfaceTiling::Linear;
    } else {
        uint32_t pixel_stride = original_width;
        switch (texture.texture_type()) {
        case SCE_GXM_TEXTURE_LINEAR:
            // when the texture is linear, the stride should be aligned to 8 pixels
            tiling = SurfaceTiling::Linear;
            pixel_stride = align(pixel_stride, 8);
            break;
        case SCE_GXM_TEXTURE_TILED:
            // tiles are 32x32
            tiling = SurfaceTiling::Tiled;
            pixel_stride = align(pixel_stride, 32);
            break;
        case SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY:
            pixel_stride = next_power_of_two(pixel_stride);
            break;
        default:
            break;
        }
        stride_bytes = pixel_stride * gxm::bits_per_pixel(base_format) / 8;
    }
    if (stride_bytes == 0 || width == 0 || height == 0)
        return std::nullopt;

    uint32_t total_surface_size = stride_bytes * original_height;
    if (tiling == SurfaceTiling::Linear && original_height > 0) {
        // A linear region ends with its last row, not a whole stride later. Measured in full rows a
        // region that starts part way along one looks like it runs off the end of its surface.
        total_surface_size = stride_bytes * (original_height - 1)
            + original_width * gxm::bits_per_pixel(base_format) / 8;
    }

    // Overlapping surfaces can use different layouts for the same guest memory.
    auto ite = color_address_lookup.upper_bound(address);
    bool found = false;
    while (ite != color_address_lookup.begin()) {
        --ite;
        if (uint64_t(ite->first) + ite->second->total_bytes > address
            && ite->second->tiling == tiling && ite->second->stride_bytes == stride_bytes) {
            found = true;
            break;
        }
    }
    if (!found)
        return std::nullopt;

    ColorSurfaceCacheInfo &info = *ite->second;
    DKContext *context = static_cast<DKContext *>(state.context);
    const uint64_t scene_timestamp = context->scene_timestamp;
    if (state.mem) {
#ifdef VITA3K_IDENTITY_MEMORY
        const bool watch_hit = consume_write_watch(info);
        if (watch_hit || !info.write_watch_armed || !info.write_watch_covers_all)
            update_guest_content(*state.mem, info, watch_hit);
        if (watch_hit)
            arm_write_watch(*state.mem, info);
#else
        update_guest_content(*state.mem, info);
#endif
    }

    // guest writes cannot be trapped: compare with what was written back
    if (state.mem && check_synced_surface_dirty(*state.mem, info, scene_timestamp))
        // Guest wrote to the surface backing memory since it was rendered, so GPU data is stale.
        return std::nullopt;
    if (info.dirty)
        return std::nullopt;

    const Swizzle swizzle = texture::translate_swizzle(gxm::get_format(texture));
    const SceGxmColorFormat requested_format = base_format == info.format ? info.guest_format : static_cast<SceGxmColorFormat>(base_format);
    DkImageFormat dk_format = color::translate_surface_format(requested_format);
    if (dk_format == DkImageFormat_None)
        return std::nullopt;

    const bool is_srgb = texture.gamma_mode != 0;
    if (is_srgb) {
        if (dk_format == DkImageFormat_RGBA8_Unorm)
            dk_format = DkImageFormat_RGBA8_Unorm_sRGB;
        else
            LOG_WARN_ONCE("Trying to use gamma correction with a non-compatible format");
    }

    if (base_format != info.format
        && (get_host_pixels(info.guest_format, info.texture.format) != HostPixels::Guest || get_host_pixels(requested_format, dk_format) != HostPixels::Guest))
        // Expanded surfaces cannot be reinterpreted as a different guest format.
        return std::nullopt;

    // Check if we can use this surface
    const bool addr_in_range_of_cache = ((address + total_surface_size) <= (ite->first + info.total_bytes + 4));

    if (ite->first != address && !addr_in_range_of_cache)
        // persona 4 sample from the top of a texture while the bottom wasn't rendered to, the fact that both the surface and
        // the texture start at the same location should be enough
        return std::nullopt;

    const uint32_t bytes_per_pixel_requested = gxm::bits_per_pixel(base_format) / 8;
    const uint32_t bytes_per_pixel_in_store = gxm::bits_per_pixel(info.format) / 8;
    if (bytes_per_pixel_requested == 0 || bytes_per_pixel_in_store == 0)
        return std::nullopt;

    if (std::max(bytes_per_pixel_requested, bytes_per_pixel_in_store) % std::min(bytes_per_pixel_requested, bytes_per_pixel_in_store) != 0)
        return std::nullopt;

    // Unsigned sampling preserves distinct F16 byte patterns that SNORM would merge.
    const auto store_is_f16 = [](SceGxmColorBaseFormat f) {
        return f == SCE_GXM_COLOR_BASE_FORMAT_F16
            || f == SCE_GXM_COLOR_BASE_FORMAT_F16F16
            || f == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16;
    };
    const bool raw_bits_cast = allow_raw_bits && base_format == SCE_GXM_COLOR_BASE_FORMAT_F32F32
        && info.format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16
        && swizzle[0] == DkImageSwizzle_Red && swizzle[1] == DkImageSwizzle_Green
        && info.swizzle == rgba_mapping;

    const bool is_typeless_cast = bytes_per_pixel_requested != bytes_per_pixel_in_store;
    // Copy in the store gamma to preserve bytes; apply the requested gamma through the view.
    // A typeless view of a float store carries bit patterns, not colours: its gamma bit is
    // ignored (Resistance / Black Ops rebuild halves from it and go dark if it is decoded).
    const bool cast_keeps_gamma = is_typeless_cast && is_rgba8(dk_format) && !store_is_f16(info.format);
    const DkImageFormat cast_view_format = raw_bits_cast ? DkImageFormat_RGBA16_Unorm
        : is_typeless_cast
        ? (store_is_f16(info.format) ? unsigned_sibling(srgb_to_linear(dk_format)) : srgb_to_linear(dk_format))
        : ((is_rgba8(dk_format) && is_rgba8(info.texture.format)) ? info.texture.format : dk_format);
    const DkImageFormat cast_sampled_format = raw_bits_cast ? cast_view_format
        : is_typeless_cast
        ? (cast_keeps_gamma ? dk_format : cast_view_format)
        : dk_format;
    const bool cast_needs_alt_gamma = is_rgba8(cast_view_format)
        && (is_typeless_cast ? cast_keeps_gamma : is_rgba8(info.texture.format));

    // TODO: this is true only for linear textures (and also kind of for tiled textures) (and in this case start_x = 0),
    // for swizzled textures this is different
    const uint32_t data_delta = address - ite->first;
    const uint32_t start_sourced_line = static_cast<uint32_t>((data_delta / stride_bytes) * state.res_multiplier);
    const uint32_t start_x = static_cast<uint32_t>((data_delta % stride_bytes) / bytes_per_pixel_requested * state.res_multiplier);

    const uint32_t guard_native_byte_offset = data_delta % stride_bytes;
    const uint32_t guard_sub_texel_byte = guard_native_byte_offset % bytes_per_pixel_in_store;
    const uint32_t guard_ratio = bytes_per_pixel_in_store / bytes_per_pixel_requested;
    const bool cast_phase_hi = is_typeless_cast && guard_ratio != 0
        && (guard_sub_texel_byte / bytes_per_pixel_requested) != 0;

    // A word-offset view changes the cast layout, invalidating earlier copies.
    if (cast_phase_hi && !info.has_phase_view) {
        info.has_phase_view = true;
        phase_view_surfaces[ite->first] = info.format;
        for (CastedTexture &casted_texture : info.casted_textures)
            casted_texture.scene_timestamp = 0;
    }

    // The second half of a texel is half a texel further for the game, but not in an upscaled surface:
    // each half is copied to an image of its own.
    const bool is_word_copy = is_typeless_cast && info.has_phase_view && state.res_multiplier != 1.0f
        && bytes_per_pixel_in_store == 8 && bytes_per_pixel_requested == 4 && guard_native_byte_offset < bytes_per_pixel_in_store && start_sourced_line == 0;

    // the halves hold something else than colors: draw them bit for bit from now on
    if (info.format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16 && base_format != info.format)
        info.raw_bits = true;

    // start_x is in texels of the read, which are smaller for a typeless one
    if (start_sourced_line >= info.height || (!is_typeless_cast && start_x >= info.width))
        return std::nullopt;
    if (start_sourced_line + height > info.height)
        LOG_WARN_ONCE("Trying to use texture partially in the surface cache");

    // We should be able to use this texture, so set it as mru
    color_surface_queue.set_as_mru(&info);

    const bool is_same_image = context->current_color_image == &info.texture;

    // An image with more components than the format has ones that the texture must not show
    const bool other_components = swizzle != info.swizzle || get_image_format(info.guest_format) != info.format
        || (swizzle[3] == DkImageSwizzle_One && get_component_count(info.texture.format) == 4);
    const auto sample_whole_surface = [&](bool use_alternate, const Swizzle &mapping) -> TextureLookupResult {
        if (!use_alternate)
            return { info.texture.slot, info.texture.format };
        return { retrieve_alternate_view(info, dk_format, mapping), dk_format };
    };

    if (!is_same_image && state.features.use_texture_viewport && base_format == info.format) {
        // use a texture viewport
        *texture_viewport = {
            .ratio = {
                original_width / static_cast<float>(info.original_width),
                original_height / static_cast<float>(info.original_height) },
            .offset = { start_x / static_cast<float>(info.width), start_sourced_line / static_cast<float>(info.height) }
        };

        // use the other view with the correct swizzle / gamma correction if anything differs
        const bool use_alternate = dk_format != info.texture.format || other_components;
        TextureLookupResult result = sample_whole_surface(use_alternate, color_to_texture_swizzle(info.swizzle, swizzle));
        result.format = info.texture.format;
        return result;
    }

    if (!is_same_image && start_sourced_line == 0 && start_x == 0 && info.width == width && info.height == height && info.format == base_format) {
        const bool use_alternate = other_components || dk_format != info.texture.format;
        return sample_whole_surface(use_alternate, color_to_texture_swizzle(info.swizzle, swizzle));
    }

    // a part of the surface, another format or the target of the scene: read a copy made before the draws
    std::vector<CastedTexture> &casted_vec = info.casted_textures;
    CastedTexture *casted = nullptr;

    // find the swizzle we need to apply
    Swizzle resulting_swizzle = swizzle;
    // Only take into consideration the current swizzle when it makes sense
    // (Not perfect but better than doing this all the time)
    if (raw_bits_cast)
        resulting_swizzle = rgba_mapping;
    else if (!is_typeless_cast && get_component_count(info.texture.format) == get_component_count(dk_format))
        resulting_swizzle = color_to_texture_swizzle(info.swizzle, swizzle);

    // the opposite-gamma view shares the bytes of the copy
    const auto cast_lookup = [&](const CastedTexture &cast) {
        const bool use_alt_gamma = cast.alt_gamma_slot != BLANK_IMAGE_SLOT && cast_sampled_format != cast.texture.format;
        return TextureLookupResult{
            .slot = use_alt_gamma ? cast.alt_gamma_slot : cast.texture.slot,
            .format = use_alt_gamma ? cast_sampled_format : cast.texture.format,
            .has_mipmaps = false,
            .is_typeless_cast = is_typeless_cast && !info.has_phase_view,
            .cast_phase_hi = cast_phase_hi,
            .is_raw_bits = raw_bits_cast,
            .is_cast_phase_view = is_typeless_cast && info.has_phase_view
        };
    };

    for (CastedTexture &cast : casted_vec) {
        if (cast.cropped_height == height && cast.cropped_width == width && cast.cropped_y == start_sourced_line && cast.cropped_x == start_x
            && cast.format == base_format && cast.texture.format == cast_view_format && cast.swizzle == resulting_swizzle) {
            casted = &cast;
            if (casted->is_word_copy != is_word_copy) {
                // made before the game read the second half
                release_slot(casted->alt_gamma_slot);
                state.destroy_image(casted->raw_copy_image);
                state.destroy_image(casted->texture);
                casted_vec.erase(casted_vec.begin() + (casted - casted_vec.data()));
                casted = nullptr;
                break;
            }
            if (casted->scene_timestamp == scene_timestamp || (casted->scene_timestamp != 0 && casted->written_scene == info.written_scene))
                // already copied for this scene, or since the surface was last drawn to
                return cast_lookup(*casted);
            break;
        }
    }

    if (casted == nullptr) {
        // Try to crop + cast
        casted_vec.emplace_back();
        casted = &casted_vec.back();
        casted->cropped_x = start_x;
        casted->cropped_y = start_sourced_line;
        casted->cropped_width = width;
        casted->cropped_height = height;
        casted->format = base_format;
        casted->swizzle = resulting_swizzle;
        casted->is_word_copy = is_word_copy;

        // Cropped casts use native dimensions to match guest UVs; full-width reads stay upscaled.
        const bool full_width_read = (start_x == 0) && (width == info.width);
        uint32_t cast_width = width;
        uint32_t cast_height = height;
        if (!is_typeless_cast && !full_width_read) {
            cast_width = original_width;
            cast_height = original_height;
        } else if (is_word_copy) {
            cast_width = info.width;
            cast_height = info.height;
        }

        uint32_t flags = 0;
        if (can_blit(cast_view_format))
            flags |= DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
        if (is_word_copy)
            flags |= DkImageFlags_UsageRender;
        if (!state.create_image(casted->texture, cast_view_format, cast_width, cast_height, flags)) {
            casted_vec.pop_back();
            return std::nullopt;
        }

        DkImageView view = casted->texture.view();
        std::copy(resulting_swizzle.begin(), resulting_swizzle.end(), view.swizzle);
        casted->texture.slot = state.allocate_image_slot(view);
        if (cast_needs_alt_gamma) {
            view.format = (cast_view_format == DkImageFormat_RGBA8_Unorm_sRGB) ? DkImageFormat_RGBA8_Unorm : DkImageFormat_RGBA8_Unorm_sRGB;
            casted->alt_gamma_slot = state.allocate_image_slot(view);
        }
    }

    casted->scene_timestamp = scene_timestamp;
    // the scene can still draw to its target
    casted->written_scene = is_same_image ? 0 : info.written_scene;

    const DkCmdBuf cmd = state.pre_cmd;
    const DkImageView src_view = info.texture.view();
    const DkImageView dst_view = casted->texture.view();

    if (!is_typeless_cast) {
        const uint32_t src_w = std::min<uint32_t>(width, info.width - start_x);
        const uint32_t src_h = std::min<uint32_t>(height, info.height - start_sourced_line);
        // Clip the destination proportionally when the source is smaller than requested.
        const uint32_t dst_w = std::max<uint32_t>(1, casted->texture.width * src_w / width);
        const uint32_t dst_h = std::max<uint32_t>(1, casted->texture.height * src_h / height);

        const DkImageRect src_rect{ start_x, start_sourced_line, 0, src_w, src_h, 1 };
        const DkImageRect dst_rect{ 0, 0, 0, dst_w, dst_h, 1 };

        // Copy matching extents to preserve bits; blits convert between formats.
        const bool is_reinterpretation = info.texture.format != casted->texture.format;
        const bool same_texel_size = get_bytes_per_block(info.texture.format) == get_bytes_per_block(casted->texture.format);
        const bool bit_copy = same_texel_size && src_w == dst_w && src_h == dst_h;
        const bool can_blit_both = can_blit(info.texture.format) && can_blit(casted->texture.format);

        if (bit_copy) {
            state.pre_copy_barrier();
            dkCmdBufCopyImage(cmd, &src_view, &src_rect, &dst_view, &dst_rect, 0);
        } else if (raw_bits_cast && can_blit(DkImageFormat_RGBA16_Unorm)) {
            // Resize words only after copying them into a format without NaN encodings.
            Image &carrier = casted->raw_copy_image;
            if (!carrier || carrier.width != src_w || carrier.height != src_h) {
                state.destroy_image(carrier);
                state.create_image(carrier, DkImageFormat_RGBA16_Unorm, src_w, src_h, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine);
            }
            if (carrier) {
                const DkImageView carrier_view = carrier.view();
                const DkImageRect carrier_rect{ 0, 0, 0, src_w, src_h, 1 };
                state.pre_copy_barrier();
                dkCmdBufCopyImage(cmd, &src_view, &src_rect, &carrier_view, &carrier_rect, 0);
                state.pre_blit_barrier();
                dkCmdBufBlitImage(cmd, &carrier_view, &carrier_rect, &dst_view, &dst_rect, DkBlitFlag_FilterNearest, 0);
            }
        } else if (can_blit_both) {
            // Packed data and 32-bit float color formats require nearest filtering.
            const bool force_nearest_blit = is_reinterpretation
                || is_non_filterable_float_format(info.texture.format)
                || is_non_filterable_float_format(casted->texture.format);
            state.pre_blit_barrier();
            dkCmdBufBlitImage(cmd, &src_view, &src_rect, &dst_view, &dst_rect,
                force_nearest_blit ? DkBlitFlag_FilterNearest : DkBlitFlag_FilterLinear, 0);
        } else if (same_texel_size) {
            // nothing scales these formats, copy the part that fits
            const uint32_t copy_w = std::min(src_w, casted->texture.width);
            const uint32_t copy_h = std::min(src_h, casted->texture.height);
            const DkImageRect src_part{ start_x, start_sourced_line, 0, copy_w, copy_h, 1 };
            const DkImageRect dst_part{ 0, 0, 0, copy_w, copy_h, 1 };
            state.pre_copy_barrier();
            dkCmdBufCopyImage(cmd, &src_view, &src_part, &dst_view, &dst_part, 0);
        } else {
            LOG_ERROR_ONCE("A surface cannot be read with the format the game asks for");
        }
    } else if (is_word_copy) {
        LOG_INFO_ONCE("Game reads the halves of the texels of a surface");
        copy_word(info, casted->texture, cast_phase_hi ? 1 : 0);
    } else {
        LOG_INFO_ONCE("Game is doing typeless copies");
        // the rows go through a buffer, to be read again with the other texel size
        // whole texels of both sizes, also at scales like 0.75x
        const uint32_t row_bytes = align(static_cast<uint32_t>((info.stride_bytes / bytes_per_pixel_in_store) * state.res_multiplier) * bytes_per_pixel_in_store,
            std::max(bytes_per_pixel_requested, bytes_per_pixel_in_store));
        const uint32_t copy_h = std::min<uint32_t>(height, info.height - start_sourced_line);
        const uint32_t start_bytes = start_x * bytes_per_pixel_requested;
        const uint32_t store_row_bytes = info.width * bytes_per_pixel_in_store;
        const uint32_t copy_w = std::min<uint32_t>({ width, casted->texture.width,
            start_bytes < row_bytes ? (row_bytes - start_bytes) / bytes_per_pixel_requested : 0 });

        if (store_row_bytes > row_bytes || copy_w == 0 || copy_h == 0
            || !reserve_typeless_buffer(row_bytes * copy_h + start_bytes)) {
            LOG_ERROR_ONCE("A typeless copy of a surface could not be made");
            casted->written_scene = 0;
        } else {
            state.pre_copy_barrier();
            const DkCopyBuf rows{ typeless_buffer.gpu, row_bytes, 0 };
            const DkImageRect src_rect{ 0, start_sourced_line, 0, info.width, copy_h, 1 };
            dkCmdBufCopyImageToBuffer(cmd, &src_view, &src_rect, &rows, 0);

            const DkCopyBuf words{ typeless_buffer.gpu + start_bytes, row_bytes, 0 };
            const DkImageRect dst_rect{ 0, 0, 0, copy_w, copy_h, 1 };
            dkCmdBufCopyBufferToImage(cmd, &words, &dst_view, &dst_rect, 0);
        }
    }

    return cast_lookup(*casted);
}

std::optional<TextureLookupResult> DKSurfaceCache::retrieve_color_surface_as_cube_texture(const SceGxmTexture &texture, SceGxmColorBaseFormat base_format) {
    const Address base_address = texture.data_addr << 2;
    const uint32_t face_stride = renderer::texture::cube_face_stride(texture);
    if (!base_address || face_stride == 0)
        return std::nullopt;

    const uint32_t original_width = gxm::get_width(texture);
    const uint32_t original_height = gxm::get_height(texture);
    if (original_width == 0 || original_width != original_height)
        return std::nullopt;

    DKContext *context = static_cast<DKContext *>(state.context);
    const uint64_t scene_timestamp = context->scene_timestamp;

    // Fast path: static cubemaps have no face in color_address_lookup and return immediately.
    std::array<ColorSurfaceCacheInfo *, 6> faces{};
    ColorSurfaceCacheInfo *ref = nullptr;
    for (uint32_t f = 0; f < 6; f++) {
        const auto it = color_address_lookup.find(base_address + f * face_stride);
        if (it == color_address_lookup.end())
            continue;
        ColorSurfaceCacheInfo &info = *it->second;
        if (state.mem) {
            update_guest_content(*state.mem, info);
            if (check_synced_surface_dirty(*state.mem, info, scene_timestamp))
                continue;
        }
        if (info.dirty)
            continue;
        if (info.format != base_format || info.original_width != original_width || info.original_height != original_height)
            continue;
        if (!ref)
            ref = &info;
        else if (info.width != ref->width || info.height != ref->height || info.texture.format != ref->texture.format || info.swizzle != ref->swizzle)
            continue;
        faces[f] = &info;
    }
    if (!ref)
        return std::nullopt;

    for (ColorSurfaceCacheInfo *face : faces) {
        if (face)
            color_surface_queue.set_as_mru(face);
    }

    const Swizzle requested_swizzle = texture::translate_swizzle(gxm::get_format(texture));
    const Swizzle resulting_swizzle = color_to_texture_swizzle(ref->swizzle, requested_swizzle);
    const DkImageFormat storage_format = ref->texture.format;
    DkImageFormat sampled_format = storage_format;
    if (is_rgba8(storage_format))
        sampled_format = texture.gamma_mode ? DkImageFormat_RGBA8_Unorm_sRGB : DkImageFormat_RGBA8_Unorm;

    CubeSurfaceCacheInfo *cube = nullptr;
    for (CubeSurfaceCacheInfo &entry : cube_surfaces) {
        if (entry.texture && entry.base_address == base_address
            && entry.original_width == original_width && entry.original_height == original_height
            && entry.texture.width == ref->width && entry.texture.height == ref->height
            && entry.storage_format == storage_format && entry.sampled_format == sampled_format
            && entry.swizzle == resulting_swizzle) {
            cube = &entry;
            break;
        }
    }

    if (!cube) {
        if (cube_surfaces.size() >= max_cube_surfaces) {
            auto victim = std::min_element(cube_surfaces.begin(), cube_surfaces.end(),
                [](const CubeSurfaceCacheInfo &a, const CubeSurfaceCacheInfo &b) { return a.last_used_scene < b.last_used_scene; });
            state.destroy_image(victim->texture);
            *victim = {};
            cube = &(*victim);
        } else {
            cube_surfaces.emplace_back();
            cube = &cube_surfaces.back();
        }

        if (!state.create_image(cube->texture, storage_format, ref->width, ref->height, 0, 1, true))
            return std::nullopt;

        DkImageView view = cube->texture.view();
        view.format = sampled_format;
        std::copy(resulting_swizzle.begin(), resulting_swizzle.end(), view.swizzle);
        cube->texture.slot = state.allocate_image_slot(view);
        if (cube->texture.slot == BLANK_IMAGE_SLOT) {
            state.destroy_image(cube->texture);
            return std::nullopt;
        }
        cube->base_address = base_address;
        cube->original_width = original_width;
        cube->original_height = original_height;
        cube->storage_format = storage_format;
        cube->sampled_format = sampled_format;
        cube->swizzle = resulting_swizzle;
    }

    cube->last_used_scene = scene_timestamp;

    const DkCmdBuf cmd = state.pre_cmd;
    const DkImageView dst_view = cube->texture.view();
    const uint32_t cube_w = cube->texture.width;
    const uint32_t cube_h = cube->texture.height;

    for (uint32_t f = 0; f < 6; f++) {
        ColorSurfaceCacheInfo *const face = faces[f];
        if (face) {
            if (cube->face_surface[f] == face && cube->face_generation[f] == face->generation && cube->face_written_scene[f] == face->written_scene)
                continue;
            const DkImageView src_view = face->texture.view();
            const DkImageRect src_rect{ 0, 0, 0, cube_w, cube_h, 1 };
            const DkImageRect dst_rect{ 0, 0, f, cube_w, cube_h, 1 };
            state.pre_copy_barrier();
            dkCmdBufCopyImage(cmd, &src_view, &src_rect, &dst_view, &dst_rect, 0);
            cube->face_surface[f] = face;
            cube->face_generation[f] = face->generation;
            cube->face_written_scene[f] = face->written_scene;
            cube->static_loaded[f] = false;
        } else if (!cube->static_loaded[f] || cube->face_surface[f] != nullptr) {
            const Address face_addr = base_address + f * face_stride;
            const uint32_t layout_w = next_power_of_two(original_width);
            const uint32_t layout_h = next_power_of_two(original_height);
            const uint32_t bpp = gxm::bits_per_pixel(base_format);
            const uint32_t src_bytes = (layout_w * layout_h * bpp) / 8;
            const uint32_t texel_bytes = get_bytes_per_block(storage_format);
            bool uploaded = false;

            if (state.mem && base_format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8 && texel_bytes == 4
                && is_valid_addr_range_size(*state.mem, face_addr, src_bytes)) {
                std::vector<uint8_t> linear(size_t(layout_w) * layout_h * 4);
                layout::to_linear({ layout::Type::Swizzled, layout_w, layout_h, layout_w, 4 }, Ptr<const uint8_t>(face_addr).get(*state.mem),
                    linear.data(), layout_w * 4, { 0, 0, layout_w, layout_h });
                const uint32_t row_bytes = original_width * 4;
                const uint32_t upload_bytes = row_bytes * original_height;
                DkGpuAddr staging_addr;
                if (upload_bytes <= state.rings[RING_STAGING].size() / 2) {
                    if (uint8_t *const staging = state.rings[RING_STAGING].allocate(upload_bytes, staging_addr)) {
                        const auto order = memory_order(ref->swizzle);
                        for (uint32_t y = 0; y < original_height; y++) {
                            renderer::texture::copy_rgba8_to_shader_order(
                                staging + size_t(y) * row_bytes, linear.data() + size_t(y) * layout_w * 4, original_width, order);
                        }
                        const DkCopyBuf copy_src{ staging_addr, row_bytes, 0 };
                        if (cube_w == original_width && cube_h == original_height) {
                            const DkImageRect dst_rect{ 0, 0, f, original_width, original_height, 1 };
                            state.pre_copy_barrier(true);
                            dkCmdBufCopyBufferToImage(cmd, &copy_src, &dst_view, &dst_rect, 0);
                            uploaded = true;
                        } else if (can_blit(storage_format)) {
                            Image native, scaled;
                            if (state.create_image(native, storage_format, original_width, original_height, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)
                                && state.create_image(scaled, storage_format, cube_w, cube_h, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)) {
                                const DkImageView native_view = native.view();
                                const DkImageView scaled_view = scaled.view();
                                const DkImageRect native_rect{ 0, 0, 0, original_width, original_height, 1 };
                                const DkImageRect scaled_rect{ 0, 0, 0, cube_w, cube_h, 1 };
                                const DkImageRect dst_rect{ 0, 0, f, cube_w, cube_h, 1 };
                                state.pre_copy_barrier(true);
                                dkCmdBufCopyBufferToImage(cmd, &copy_src, &native_view, &native_rect, 0);
                                state.pre_blit_barrier();
                                dkCmdBufBlitImage(cmd, &native_view, &native_rect, &scaled_view, &scaled_rect, DkBlitFlag_FilterLinear, 0);
                                state.pre_copy_barrier();
                                dkCmdBufCopyImage(cmd, &scaled_view, &scaled_rect, &dst_view, &dst_rect, 0);
                                uploaded = true;
                            }
                            state.destroy_image(scaled);
                            state.destroy_image(native);
                        }
                    }
                }
            }
            if (!uploaded && texel_bytes > 0) {
                const uint32_t row_bytes = cube_w * texel_bytes;
                const uint32_t zero_bytes = row_bytes * cube_h;
                DkGpuAddr staging_addr;
                if (zero_bytes <= state.rings[RING_STAGING].size() / 2) {
                    if (uint8_t *const staging = state.rings[RING_STAGING].allocate(zero_bytes, staging_addr)) {
                        memset(staging, 0, zero_bytes);
                        const DkCopyBuf copy_src{ staging_addr, row_bytes, 0 };
                        const DkImageRect dst_rect{ 0, 0, f, cube_w, cube_h, 1 };
                        state.pre_copy_barrier(true);
                        dkCmdBufCopyBufferToImage(cmd, &copy_src, &dst_view, &dst_rect, 0);
                    }
                }
            }
            cube->face_surface[f] = nullptr;
            cube->face_generation[f] = 0;
            cube->face_written_scene[f] = 0;
            cube->static_loaded[f] = true;
        }
    }

    return TextureLookupResult{ cube->texture.slot, sampled_format };
}

// Tiled depth-stencil allocations include the full final 32-row tile.
static int32_t ds_rows_allocated(SurfaceTiling tiling, int32_t memory_height) {
    return (tiling == SurfaceTiling::Tiled) ? align(memory_height, 32) : memory_height;
}

bool DKSurfaceCache::begin_ds_scene_depth_check(const SceGxmDepthStencilSurface &depth_stencil,
    bool this_scene_stores, Address scene_color_addr) {
    DepthStencilSurfaceCacheInfo *cached_info = nullptr;
    if (depth_stencil.depth_data) {
        const auto it = depth_address_lookup.find(depth_stencil.depth_data.address());
        if (it != depth_address_lookup.end())
            cached_info = it->second;
    } else if (depth_stencil.stencil_data) {
        const auto it = stencil_address_lookup.find(depth_stencil.stencil_data.address());
        if (it != stencil_address_lookup.end())
            cached_info = it->second;
    }

    pending_ds_scene = cached_info;
    pending_ds_scene_stores = this_scene_stores;
    if (!cached_info)
        return true;

    const bool is_continuation = cached_info->last_scene_color_addr == scene_color_addr;
    cached_info->last_scene_color_addr = scene_color_addr;
    return cached_info->depth_content_stored || is_continuation;
}

void DKSurfaceCache::resolve_ds_scene_end(bool scene_wrote_depth) {
    if (pending_ds_scene && scene_wrote_depth)
        pending_ds_scene->depth_content_stored = pending_ds_scene_stores;
    pending_ds_scene = nullptr;
}

void DKSurfaceCache::set_stencil_address(DepthStencilSurfaceCacheInfo &info, const Ptr<void> stencil_data) {
    if (const auto it = stencil_address_lookup.find(info.surface.stencil_data.address()); it != stencil_address_lookup.end() && it->second == &info)
        stencil_address_lookup.erase(it);
    info.surface.stencil_data = stencil_data;
    if (!stencil_data)
        return;
    const auto [it, is_new] = stencil_address_lookup.try_emplace(stencil_data.address(), &info);
    if (!is_new) {
        it->second->surface.stencil_data.reset();
        it->second = &info;
    }
}

uint32_t DKSurfaceCache::retrieve_depth_stencil_view(const Image &image, std::vector<DepthStencilView> &views, const DkDsSource source, const Swizzle &mapping) {
    for (const DepthStencilView &view : views) {
        if (view.source == source && view.mapping == mapping)
            return view.slot;
    }

    DkImageView view = image.view();
    view.dsSource = source;
    std::copy(mapping.begin(), mapping.end(), view.swizzle);
    const uint32_t slot = state.allocate_image_slot(view);
    if (slot != BLANK_IMAGE_SLOT)
        views.push_back({ slot, source, mapping });
    return slot;
}

SurfaceRetrieveResult DKSurfaceCache::retrieve_depth_stencil_for_framebuffer(SceGxmDepthStencilSurface *depth_stencil, const uint32_t width, const uint32_t height) {
    // when writing we use the render target size which is already upscaled
    int32_t memory_width = static_cast<int32_t>(width / state.res_multiplier);
    int32_t memory_height = static_cast<int32_t>(height / state.res_multiplier);

    const SurfaceTiling tiling = (depth_stencil->get_type() == SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR) ? SurfaceTiling::Linear : SurfaceTiling::Tiled;

    // the depth buffer is never downscaled, and without downscaling the target already has the size in samples
    uint32_t samples_per_texel_x = 1;
    uint32_t samples_per_texel_y = 1;
    if (static_cast<DKContext *>(state.context)->record.color_surface.downscale) {
        if (target->multisample_mode != SCE_GXM_MULTISAMPLE_NONE)
            samples_per_texel_y = 2;
        if (target->multisample_mode == SCE_GXM_MULTISAMPLE_4X)
            samples_per_texel_x = 2;
    }
    memory_width *= samples_per_texel_x;
    memory_height *= samples_per_texel_y;

    const bool is_stencil_only = depth_stencil->depth_data.address() == 0;
    DepthStencilSurfaceCacheInfo *cached_info = nullptr;

    if (!is_stencil_only) {
        auto it = depth_address_lookup.find(depth_stencil->depth_data.address());
        if (it != depth_address_lookup.end())
            cached_info = it->second;
    } else {
        auto it = stencil_address_lookup.find(depth_stencil->stencil_data.address());
        if (it != stencil_address_lookup.end())
            cached_info = it->second;
    }

    if (cached_info != nullptr) {
        // this the most recently used depth-stencil surface
        ds_surface_queue.set_as_mru(cached_info);

        const bool need_remake = cached_info->texture.width < width
            || cached_info->texture.height < height
            || cached_info->stride_samples != depth_stencil->get_stride()
            || cached_info->tiling != tiling;

        // The same depth can come with stencil at another address
        if (!need_remake && !is_stencil_only && cached_info->surface.stencil_data != depth_stencil->stencil_data)
            set_stencil_address(*cached_info, depth_stencil->stencil_data);

        // depth images are not scaled: a scene with another sample rate reads the first texels
        if (!need_remake)
            return { &cached_info->texture, cached_info->texture.format };
    } else {
        // retrieve a new depth stencil
        cached_info = ds_surface_queue.get_lru();
    }

    // erase it if it was used previously
    if (cached_info->surface.depth_data)
        depth_address_lookup.erase(cached_info->surface.depth_data.address());
    set_stencil_address(*cached_info, {});
    if (cached_info->texture)
        destroy_surface(*cached_info);

    // update the lookup info
    ds_surface_queue.set_as_mru(cached_info);
    if (depth_stencil->depth_data)
        depth_address_lookup[depth_stencil->depth_data.address()] = cached_info;
    set_stencil_address(*cached_info, depth_stencil->stencil_data);

    cached_info->surface = *depth_stencil;
    cached_info->memory_width = memory_width;
    cached_info->memory_height = memory_height;
    cached_info->samples_per_texel_x = samples_per_texel_x;
    cached_info->samples_per_texel_y = samples_per_texel_y;
    cached_info->stride_samples = depth_stencil->get_stride();
    cached_info->tiling = tiling;
    cached_info->depth_content_stored = true;
    cached_info->last_scene_color_addr = 0;

    uint32_t bytes_per_sample;
    switch (depth_stencil->get_format()) {
    case SCE_GXM_DEPTH_STENCIL_FORMAT_S8:
        bytes_per_sample = 1;
        break;
    case SCE_GXM_DEPTH_STENCIL_FORMAT_D16:
        bytes_per_sample = 2;
        break;
    default:
        bytes_per_sample = 4;
        break;
    }
    cached_info->total_bytes = bytes_per_sample * depth_stencil->get_stride() * ds_rows_allocated(tiling, memory_height);

    Image &image = cached_info->texture;
    if (!state.create_image(image, DkImageFormat_Z24S8, width, height, DkImageFlags_UsageRender)) {
        if (depth_stencil->depth_data)
            depth_address_lookup.erase(depth_stencil->depth_data.address());
        if (depth_stencil->stencil_data)
            stencil_address_lookup.erase(depth_stencil->stencil_data.address());
        cached_info->surface = {};
        return { target->get_depthstencil() };
    }
    clear_depth_stencil_image(image);

    return { &image, image.format };
}

bool DKSurfaceCache::try_transfer_depth_gpu(Address src_address, Address dst_address, uint32_t width, uint32_t height) {
    if (src_address == dst_address)
        return false;

    const auto src_it = depth_address_lookup.find(src_address);
    const auto dst_it = depth_address_lookup.find(dst_address);
    if (src_it == depth_address_lookup.end() || dst_it == depth_address_lookup.end())
        return false;
    if (color_address_lookup.contains(src_address) || color_address_lookup.contains(dst_address))
        return false;

    DepthStencilSurfaceCacheInfo *src_info = src_it->second;
    DepthStencilSurfaceCacheInfo *dst_info = dst_it->second;
    if (!src_info || !dst_info || src_info == dst_info)
        return false;
    if (!src_info->texture || !dst_info->texture)
        return false;

    const uint32_t scaled_width = static_cast<uint32_t>(width * state.res_multiplier);
    const uint32_t scaled_height = static_cast<uint32_t>(height * state.res_multiplier);
    const uint32_t copy_width = std::min({ scaled_width, src_info->texture.width, dst_info->texture.width });
    const uint32_t copy_height = std::min({ scaled_height, src_info->texture.height, dst_info->texture.height });
    if (copy_width == 0 || copy_height == 0)
        return false;

    // after the scenes drawn so far
    const DkImageView src_view = src_info->texture.view();
    const DkImageView dst_view = dst_info->texture.view();
    const DkImageRect rect{ 0, 0, 0, copy_width, copy_height, 1 };
    state.copy_barrier();
    dkCmdBufCopyImage(state.cmd, &src_view, &rect, &dst_view, &rect, 0);
#ifndef __SWITCH2__
    state.zcull_stale = true;
#endif

    dst_info->depth_content_stored = true;
    return true;
}

std::optional<TextureLookupResult> DKSurfaceCache::retrieve_depth_stencil_as_texture(const SceGxmTexture &texture, TextureViewport *texture_viewport) {
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(gxm::get_format(texture));
    bool can_be_depth = false;
    bool can_be_stencil = false;

    uint32_t bytes_per_sample = 4;
    switch (base_format) {
        // 8bit stencil
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
        bytes_per_sample = 1;
        can_be_stencil = true;
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
        bytes_per_sample = 2;
        [[fallthrough]];
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
        can_be_depth = true;
        break;
    default:
        break;
    }
    const int32_t memory_width = gxm::get_width(texture);
    const int32_t memory_height = gxm::get_height(texture);

    SurfaceTiling tiling;
    uint32_t stride_samples;

    switch (texture.texture_type()) {
    case SCE_GXM_TEXTURE_LINEAR:
        tiling = SurfaceTiling::Linear;
        stride_samples = align(memory_width, 8);
        break;
    case SCE_GXM_TEXTURE_LINEAR_STRIDED:
        tiling = SurfaceTiling::Linear;
        stride_samples = (gxm::get_stride_in_bytes(texture) * 8) / gxm::bits_per_pixel(base_format);
        break;
    case SCE_GXM_TEXTURE_TILED:
        tiling = SurfaceTiling::Tiled;
        stride_samples = align(memory_width, 32);
        break;
    default:
        // a depth/stencil is never swizzled
        return std::nullopt;
    }

    if (stride_samples == 0 || stride_samples % 32 != 0)
        // a depth/stencil always has a stride which is a multiple of the tile size
        return std::nullopt;

    // take upscaling into account
    uint32_t width = static_cast<uint32_t>(memory_width * state.res_multiplier);
    uint32_t height = static_cast<uint32_t>(memory_height * state.res_multiplier);
    const uint32_t total_bytes = bytes_per_sample * stride_samples * memory_height;

    const uint32_t address = texture.data_addr << 2;
    uint32_t surface_address = 0;
    DepthStencilSurfaceCacheInfo *found_info = nullptr;

    if (can_be_depth) {
        // get the first depth surface with an address lower or equal to address
        auto it = depth_address_lookup.upper_bound(address);
        if (it != depth_address_lookup.begin()) {
            --it;

            // the texture must be contained entirely in the depth surface
            if (address + total_bytes <= it->first + it->second->total_bytes) {
                surface_address = it->first;
                found_info = it->second;
            }
        }
    }
    if (!found_info && can_be_stencil) {
        // get the first stencil surface with an address lower or equal to address
        auto it = stencil_address_lookup.upper_bound(address);
        if (it != stencil_address_lookup.begin()) {
            --it;

            // note: we don't support sampling the stencil from a D24S8 depth-stencil
            // so we can assume any stencil uses only 1 byte per sample
            const uint32_t surface_bytes = it->second->stride_samples * ds_rows_allocated(it->second->tiling, it->second->memory_height) * 1;

            // the texture must be contained entirely in the stencil surface
            if (address + total_bytes <= it->first + surface_bytes) {
                surface_address = it->first;
                found_info = it->second;
            }
        }
    }

    if (found_info == nullptr)
        return std::nullopt;

    DepthStencilSurfaceCacheInfo &cached_info = *found_info;
    if (tiling != cached_info.tiling || stride_samples != cached_info.stride_samples)
        return std::nullopt;

    // we sample from it, set the surface as most recently used
    ds_surface_queue.set_as_mru(found_info);

    // take MSAA into account
    width /= cached_info.samples_per_texel_x;
    height /= cached_info.samples_per_texel_y;

    const bool is_stencil = can_be_stencil;

    const uint32_t delta_samples = (address - surface_address) / bytes_per_sample;
    uint32_t delta_col_samples = delta_samples % stride_samples;
    uint32_t delta_row_samples = delta_samples / stride_samples;

    DKContext *context = static_cast<DKContext *>(state.context);
    const bool reading_ds_attachment = context->current_ds_image == &cached_info.texture;
    const bool same_dimension = memory_width == cached_info.memory_width
        && memory_height == cached_info.memory_height
        && delta_col_samples == 0
        && delta_row_samples == 0;

    const DkDsSource ds_source = is_stencil ? DkDsSource_Stencil : DkDsSource_Depth;
    const Swizzle mapping = texture::translate_swizzle(gxm::get_format(texture));

    // Sub-regions of a depth/stencil surface (e.g. cascaded shadow map atlases)
    // cannot use texture viewports: hardware edge clamping would clamp to the
    // whole surface instead of the sub-region and bleed across cascades.
    if (!reading_ds_attachment && same_dimension) {
        return TextureLookupResult{ retrieve_depth_stencil_view(cached_info.texture, cached_info.views, ds_source, mapping), cached_info.texture.format };
    }

    if (width == 0 || height == 0)
        return std::nullopt;

    DepthSurfaceView *read_only = nullptr;
    for (auto &read_surface : cached_info.read_surfaces) {
        if (read_surface.image.width == width
            && read_surface.image.height == height
            && read_surface.delta_row == delta_row_samples
            && read_surface.delta_col == delta_col_samples) {
            read_only = &read_surface;
            break;
        }
    }

    if (!read_only) {
        // no compatible read surface found
        DepthSurfaceView created{};
        created.scene_timestamp = 0;
        created.delta_col = delta_col_samples;
        created.delta_row = delta_row_samples;
        if (!state.create_image(created.image, cached_info.texture.format, width, height, DkImageFlags_UsageRender))
            return std::nullopt;
        cached_info.read_surfaces.push_back(created);
        read_only = &cached_info.read_surfaces.back();
    }

    const TextureLookupResult result{ retrieve_depth_stencil_view(read_only->image, read_only->views, ds_source, mapping), read_only->image.format };

    // copy the depth stencil only once per scene
    if (read_only->scene_timestamp == context->scene_timestamp)
        return result;
    read_only->scene_timestamp = context->scene_timestamp;

    delta_row_samples = static_cast<uint32_t>(delta_row_samples * state.res_multiplier) / cached_info.samples_per_texel_y;
    delta_col_samples = static_cast<uint32_t>(delta_col_samples * state.res_multiplier) / cached_info.samples_per_texel_x;
    if (delta_col_samples >= cached_info.texture.width || delta_row_samples >= cached_info.texture.height)
        return result;

    const uint32_t copy_width = std::min(width, cached_info.texture.width - delta_col_samples);
    const uint32_t copy_height = std::min(height, cached_info.texture.height - delta_row_samples);
    // The texture can go past the image
    if (copy_width < width || copy_height < height)
        clear_depth_stencil_image(read_only->image);
    const DkImageView src_view = cached_info.texture.view();
    const DkImageView dst_view = read_only->image.view();
    const DkImageRect src_rect{ delta_col_samples, delta_row_samples, 0, copy_width, copy_height, 1 };
    const DkImageRect dst_rect{ 0, 0, 0, copy_width, copy_height, 1 };
    state.pre_copy_barrier();
    dkCmdBufCopyImage(state.pre_cmd, &src_view, &src_rect, &dst_view, &dst_rect, 0);

    return result;
}

SurfaceRetrieveResult DKSurfaceCache::get_target_color() {
    Image *const color = target->get_color();
    Image &image = color ? *color : state.blank_image;
    return { &image, image.format, image.slot };
}

void DKSurfaceCache::retrieve_scene_targets(MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
    SurfaceRetrieveResult &color_result, SurfaceRetrieveResult &ds_result, uint32_t &width, uint32_t &height) {
    if (!color && !depth_stencil)
        LOG_ERROR_ONCE("Depth stencil and color surface are both null!");

    if (color) {
        color_result = retrieve_color_surface_for_framebuffer(mem, color);
    } else {
        last_written_surface = nullptr;
        color_result = get_target_color();
    }

    if (depth_stencil)
        ds_result = retrieve_depth_stencil_for_framebuffer(depth_stencil, target->width, target->height);
    else
        ds_result = { target->get_depthstencil() };

    width = color_result.image->width;
    height = color_result.image->height;
    if (ds_result.image) {
        width = std::min(width, ds_result.image->width);
        height = std::min(height, ds_result.image->height);
    }
}

} // namespace renderer::deko3d
