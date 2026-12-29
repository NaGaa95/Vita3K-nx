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

#include <config/state.h>
#include <gxm/functions.h>
#include <mem/functions.h>
#include <renderer/functions.h>
#include <util/align.h>
#include <util/log.h>

#include <switch.h>

#include <arm_neon.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace renderer::deko3d {

static void record_draw_rect(DKContext &context) {
    // The draw can reach past the viewport, in the guard band
    const DkScissor &drawn = context.scissor_set;
    if (drawn.width && drawn.height) {
        context.draw_rect_x0 = std::min(context.draw_rect_x0, static_cast<int32_t>(drawn.x));
        context.draw_rect_y0 = std::min(context.draw_rect_y0, static_cast<int32_t>(drawn.y));
        context.draw_rect_x1 = std::max(context.draw_rect_x1, static_cast<int32_t>(drawn.x + drawn.width));
        context.draw_rect_y1 = std::max(context.draw_rect_y1, static_cast<int32_t>(drawn.y + drawn.height));
    }

    const float vx1f = context.viewport.x + context.viewport.width;
    const float vy1f = context.viewport.y + context.viewport.height;
    if (!std::isfinite(context.viewport.x) || !std::isfinite(context.viewport.y)
        || !std::isfinite(vx1f) || !std::isfinite(vy1f))
        return;

    const int32_t sx0 = static_cast<int32_t>(context.scissor.x);
    const int32_t sy0 = static_cast<int32_t>(context.scissor.y);
    const int32_t sx1 = sx0 + static_cast<int32_t>(context.scissor.width);
    const int32_t sy1 = sy0 + static_cast<int32_t>(context.scissor.height);
    const int32_t vx0 = static_cast<int32_t>(std::floor(context.viewport.x));
    const int32_t vy0 = static_cast<int32_t>(std::floor(context.viewport.y));
    const int32_t vx1 = static_cast<int32_t>(std::ceil(vx1f));
    const int32_t vy1 = static_cast<int32_t>(std::ceil(vy1f));
    const int32_t x0 = std::max(sx0, vx0);
    const int32_t y0 = std::max(sy0, vy0);
    const int32_t x1 = std::min(sx1, vx1);
    const int32_t y1 = std::min(sy1, vy1);

    if (x1 <= x0 || y1 <= y0)
        return;

    const uint32_t max_pixels = context.state.surface_sync_max_pixels.load(std::memory_order_relaxed);
    const float scale = context.state.res_multiplier * context.state.res_multiplier;
    if (max_pixels && static_cast<float>(x1 - x0) * static_cast<float>(y1 - y0) <= static_cast<float>(max_pixels) * scale) {
        context.small_draw_x0 = std::min(context.small_draw_x0, x0);
        context.small_draw_y0 = std::min(context.small_draw_y0, y0);
        context.small_draw_x1 = std::max(context.small_draw_x1, x1);
        context.small_draw_y1 = std::max(context.small_draw_y1, y1);
    }
}

// The copy of a read-only buffer that an earlier draw of the scene made, if it is still there.
static bool reuse_storage_copy(DKContext &context, const Address address, const uint32_t size, DkBufExtents &extents) {
    DKState &state = context.state;
    const Ring &ring = state.rings[RING_VERTEX];
    const DKContext::StorageCopy &last = context.storage_copies[(address >> 4) % context.storage_copies.size()];
    if (last.address != address || last.size < size
        || last.scene_timestamp != context.scene_timestamp
        || last.submission_head != state.submission_head
        || last.generation != context.storage_copy_generation
        || ring.get_head() - last.ring_position > ring.size() / 2)
        return false;

    // It is data of this draw too: a submission made to free room, while the draw is prepared, must not release it.
    state.hold_draw_data();
    state.held_ring_heads[RING_VERTEX] = std::min(state.held_ring_heads[RING_VERTEX], last.ring_position);
    extents = { last.copy, last.size };
    return true;
}

// read and written in place when its memory is imported
static void set_storage_buffer(DKContext &context, MemState &mem, const ShaderProgram &program, const bool vertex_shader, const int block_num, uint32_t size, Ptr<uint8_t> data) {
    DKState &state = context.state;
    const bool is_store = (program.deko3d_buffers.store_mask & (1u << block_num)) != 0;
    const uint32_t declared = program.uniform_buffer_sizes.at(block_num) * 4;
    uint32_t read_size = program.uniform_read_sizes.at(block_num);
    if (read_size == 0 && program.uniform_buffer_sizes.at(block_num) >= SCE_GXM_MAX_UB_IN_FLOAT_UNIT) {
        // Unknown-size / unbounded memory buffers (such as gSkinningMatrices, g_mSkinTransforms,
        // or stripped shaders) are skipped by get_uniform_read_sizes so Vulkan binds their whole
        // mapping; expose at least 16 KiB (256 4x4 bone matrices) here, clamped below to the
        // mapped region or contiguous valid guest pages.
        read_size = std::max<uint32_t>(declared, KiB(16));
    }
    size = std::max<uint32_t>(std::min<uint32_t>(size, declared), read_size);
    if (!is_store) {
        if (const DkBufExtents surface_extents = state.surface_cache.retrieve_color_surface_as_buffer(data.address(), size); surface_extents.size) {
            (vertex_shader ? context.vertex_storage : context.fragment_storage)[block_num] = surface_extents;
            context.has_storage = true;
            return;
        }
        if (DkBufExtents copied{}; reuse_storage_copy(context, data.address(), size, copied)) {
            (vertex_shader ? context.vertex_storage : context.fragment_storage)[block_num] = copied;
            context.has_storage = true;
            return;
        }
    }
    // One Piece: Burning Blood stores more vertices than the array in its program has
    DkBufExtents extents = state.get_mapping_from(data.address(), is_store ? std::max<uint32_t>(size, KiB(256)) : size);
    if (extents.size) {
        size = extents.size;
    } else if (!is_valid_addr_range_size(mem, data.address(), size)) {
        // An indexed memory buffer may sit near the end of an unmapped allocation:
        // clamp to the contiguous valid guest pages starting at data.address().
        const uint64_t addr = data.address();
        uint32_t valid = 0;
        if (is_valid_addr(mem, static_cast<Address>(addr))) {
            const uint64_t first_page_end = (addr & ~uint64_t{ 0xFFF }) + KiB(4);
            valid = static_cast<uint32_t>(std::min<uint64_t>(size, first_page_end - addr));
            while (valid < size && addr + valid < 0x100000000ULL && is_valid_addr(mem, static_cast<Address>(addr + valid))) {
                valid = static_cast<uint32_t>(std::min<uint64_t>(size, static_cast<uint64_t>(valid) + KiB(4)));
            }
        }
        size = valid;
    }
    if (size == 0 || !is_valid_addr_range_size(mem, data.address(), size))
        return;

    if (extents.size) {
#ifdef VITA3K_IDENTITY_MEMORY
        if (!is_store && size <= state.rings[RING_VERTEX].size() / 4
            && !state.guest_mirror.is_current(data.address(), size)
            && state.guest_mirror.is_hot(data.address(), size)) {
            extents = {};
        } else {
            state.storage_changed |= state.clean_guest_range(data.get(mem), size) > state.invalidated_clean;
            if (is_store)
                state.guest_mirror.keep_gpu_writes(data.address(), size);
        }
#else
        if (is_store)
            state.flush_guest_range(data.get(mem), size);
        else
            state.storage_changed |= state.clean_guest_range(data.get(mem), size) > state.invalidated_clean;
#endif
    }
    if (is_store)
        context.storage_copy_generation++;
    if (!extents.size) {
        if (is_store)
            LOG_ERROR_ONCE("A program stores to memory that is not mapped for the GPU, which is lost");
        // the size can be lower than the one asked for above
        if (is_store || !reuse_storage_copy(context, data.address(), size, extents)) {
            state.hold_draw_data();
            const uint64_t ring_position = state.rings[RING_VERTEX].get_head();
            uint8_t *const copy = state.rings[RING_VERTEX].allocate(size, extents.addr);
            if (!copy)
                return;
            memcpy(copy, data.get(mem), size);
            state.storage_changed = true;
            extents.size = size;
            // the allocation can have submitted what was recorded
            if (!is_store) {
                DKContext::StorageCopy &last = context.storage_copies[(data.address() >> 4) % context.storage_copies.size()];
                last = { data.address(), size, context.scene_timestamp, state.submission_head, context.storage_copy_generation, ring_position, extents.addr };
            }
        }
    }
    (vertex_shader ? context.vertex_storage : context.fragment_storage)[block_num] = extents;
    context.has_storage = true;
}

void set_uniform_buffer(DKContext &context, MemState &mem, const ShaderProgram *program, const bool vertex_shader, const int block_num, const int size, Ptr<uint8_t> data) {
    auto offset = program->uniform_buffer_data_offsets.at(block_num);
    if (offset == static_cast<std::uint32_t>(-1))
        return;
    size_t wanted = program->max_total_uniform_buffer_storage * 4;
    uint32_t buffer_size = program->uniform_buffer_sizes.at(block_num) * 4;
    if (const auto &layout = program->deko3d_buffers; layout.storage) {
        if (layout.storage_mask & (1u << block_num))
            set_storage_buffer(context, mem, *program, vertex_shader, block_num, size, data);
        // the block only holds what the program loads into registers
        if (layout.block_sizes[block_num] == 0)
            return;
        wanted = layout.block_size;
        offset = layout.block_offsets[block_num] / 4;
        buffer_size = layout.block_sizes[block_num];
    }

    DkGpuAddr &address = vertex_shader ? context.vertex_uniform_address : context.fragment_uniform_address;
    uint8_t *&destination = vertex_shader ? context.vertex_uniform_data : context.fragment_uniform_data;
    uint32_t &allocated = vertex_shader ? context.vertex_uniform_size : context.fragment_uniform_size;
    if (!destination) {
        // all the buffers of a program are in one uniform block
        allocated = static_cast<uint32_t>(std::min<size_t>(wanted, DK_UNIFORM_BUF_MAX_SIZE));
        context.state.hold_draw_data();
        destination = context.state.rings[RING_UNIFORM].allocate(align(allocated, static_cast<uint32_t>(DK_UNIFORM_BUF_ALIGNMENT)), address);
        if (!destination)
            return;
    }

    const uint32_t offset_start_upload = offset * 4;
    if (offset_start_upload >= allocated)
        return;
    const uint32_t data_size_upload = std::min<uint32_t>({ static_cast<uint32_t>(size), buffer_size, allocated - offset_start_upload });
    if (!is_valid_addr_range_size(mem, data.address(), data_size_upload))
        return;
    memcpy(destination + offset_start_upload, data.get(mem), data_size_upload);
}

static void finish_draw(DKContext &context) {
    for (auto &stream : context.record.vertex_streams) {
        stream.data = nullptr;
        stream.size = 0;
    }
    context.vertex_uniform_data = nullptr;
    context.fragment_uniform_data = nullptr;
    if (context.has_storage) {
        context.vertex_storage.fill({});
        context.fragment_storage.fill({});
        context.has_storage = false;
    }
    context.state.release_draw_data();
}

// the lowest and the highest index of a draw
struct IndexRange {
    uint32_t lowest = 0;
    uint32_t highest = 0;
};

static IndexRange index_range_of(const void *indices, size_t count, SceGxmIndexFormat format) {
    if (count == 0)
        return {};
    if (format == SCE_GXM_INDEX_FORMAT_U16) {
        const uint16_t *data = static_cast<const uint16_t *>(indices);
        uint16x8_t lowest = vdupq_n_u16(UINT16_MAX);
        uint16x8_t highest = vdupq_n_u16(0);
        size_t i = 0;
        for (; i + 8 <= count; i += 8) {
            const uint16x8_t values = vld1q_u16(data + i);
            lowest = vminq_u16(lowest, values);
            highest = vmaxq_u16(highest, values);
        }
        uint16x4_t low_half = vmin_u16(vget_low_u16(lowest), vget_high_u16(lowest));
        low_half = vpmin_u16(low_half, low_half);
        low_half = vpmin_u16(low_half, low_half);
        uint16x4_t high_half = vmax_u16(vget_low_u16(highest), vget_high_u16(highest));
        high_half = vpmax_u16(high_half, high_half);
        high_half = vpmax_u16(high_half, high_half);
        uint16_t min16 = vget_lane_u16(low_half, 0);
        uint16_t max16 = vget_lane_u16(high_half, 0);
        for (; i < count; i++) {
            min16 = std::min(min16, data[i]);
            max16 = std::max(max16, data[i]);
        }
        return { min16, max16 };
    }

    const uint32_t *data = static_cast<const uint32_t *>(indices);
    IndexRange range{ UINT32_MAX, 0 };
    for (size_t i = 0; i < count; i++) {
        range.lowest = std::min(range.lowest, data[i]);
        range.highest = std::max(range.highest, data[i]);
    }
    return range;
}

#ifndef __SWITCH2__
// Zcull rejects whole tiles from a coarse depth, which does not follow a depth written by the shader. It is turned off
// for those draws, and invalidated before the next one.
static void set_zcull_for_draw(DKState &state, bool shader_depth) {
    if (shader_depth != state.zcull_off) {
        state.zcull_off = shader_depth;
        dkCmdBufSetZcullEnable(state.cmd, !shader_depth);
    }
    if (!shader_depth && state.zcull_stale) {
        state.zcull_stale = false;
        dkCmdBufBarrier(state.cmd, DkBarrier_None, DkInvalidateFlags_Zcull);
    }
    if (shader_depth)
        state.zcull_stale = true;
}
#endif

// records everything but the draw itself, false when it cannot be drawn
static bool prepare_draw(DKContext &context, SceGxmPrimitiveType type, SceGxmIndexFormat format, Ptr<void> indices, size_t count,
    uint32_t instance_count, MemState &mem, int32_t base_vertex, DkGpuAddr &index_address) {
    DKState &state = context.state;
    GxmRecordState &record = context.record;
    const DkCmdBuf cmd = state.cmd;
    const SceGxmFragmentProgram &gxm_fragment_program = *record.fragment_program.get(mem);
    const bool maskupdate = gxm_fragment_program.is_maskupdate;

    // new list, or the renderer drew something itself
    if (context.queue_state_generation != state.queue_state_generation) {
        context.queue_state_generation = state.queue_state_generation;
        context.current_pipeline = nullptr;
        context.viewport_dirty = true;
        context.scissor_dirty = true;
        context.stencil_dirty = true;
        context.depth_bias_dirty = true;
        context.line_width_dirty = true;
        context.vertex_textures_dirty = true;
        context.fragment_textures_dirty = true;
        context.info_blocks_stale = true;
        if (context.in_renderpass)
            context.bind_targets();
    }

    if (context.refresh_pipeline || context.current_pipeline == nullptr) {
        context.refresh_pipeline = false;
        const Pipeline *const pipeline = state.shader_cache.retrieve_pipeline(context, type, true, mem);
        if (pipeline != context.current_pipeline) {
            context.current_pipeline = pipeline;
            if (pipeline)
                bind_pipeline(state, *pipeline);
        }
    }

    // its shaders are still being compiled
    if (context.current_pipeline == nullptr)
        return false;
    const Pipeline &pipeline = *context.current_pipeline;

    if (!maskupdate && pipeline.raw_color != context.raw_color_bound) {
        context.raw_color_bound = pipeline.raw_color;
        // same texels, other format
        dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
        context.bind_targets();
    }

    const bool is_line_draw = type == SCE_GXM_PRIMITIVE_LINES
        || record.front_polygon_mode == SCE_GXM_POLYGON_MODE_LINE
        || record.front_polygon_mode == SCE_GXM_POLYGON_MODE_TRIANGLE_LINE;
    // The surface is twice as large with MSAA and no downscale. The guest viewport is not halved for a surface of half the
    // size of the render target (surface_downscale).
    const bool has_msaa = context.render_target->multisample_mode;
    const bool has_downscale = record.color_surface.downscale;
    const float units_per_pixel = (has_msaa && !has_downscale) ? 2.0f : 1.0f;
    const float viewport_scale = state.res_multiplier * context.surface_downscale;
    const float screen_width = context.render_target->width / state.res_multiplier;
    const float screen_height = context.render_target->height / state.res_multiplier;
    static constexpr HostViewportLimits viewport_limits{ .max_size = { 16384.0f, 16384.0f }, .bounds = { -32768.0f, 32767.0f } };
    const float guard_band = get_host_guard_band(record, units_per_pixel, viewport_scale, screen_width / context.surface_downscale, screen_height / context.surface_downscale, viewport_limits);
    flush_dynamic_state(context, is_line_draw, guard_band, units_per_pixel);

#ifndef __SWITCH2__
    if (!maskupdate)
        set_zcull_for_draw(state, gxm_fragment_program.program.get(mem)->is_depth_replace_used() && pipeline.fragment != nullptr);
#endif

    const SceGxmVertexProgram &gxm_vertex_program = *record.vertex_program.get(mem);
    const auto &vert_render_data = gxm_vertex_program.renderer_data;
    const auto &frag_render_data = gxm_fragment_program.renderer_data;
    Ring &uniform_ring = state.rings[RING_UNIFORM];

    if (state.features.use_texture_viewport) {
        context.curr_vert_ublock.set_texture_count(vert_render_data->texture_count);
        context.curr_frag_ublock.set_texture_count(frag_render_data->texture_count);
    }

    float pixel_scale = state.res_multiplier;
    if (has_msaa && !has_downscale)
        pixel_scale *= 2;
    else if (!has_msaa && has_downscale)
        pixel_scale /= 2;

    auto &vert_ublock = context.curr_vert_ublock.base_block;
    // the viewport flips: the shader only shrinks to it, as it is larger by the guard band, and mirrors
    vert_ublock.viewport_flip = { (record.viewport_flat ? 1.0f : record.viewport_flip[0]) / guard_band, 1.0f / guard_band, 1.0f, 1.0f };
    vert_ublock.viewport_flag = (record.viewport_flat) ? 0.0f : 1.0f;
    vert_ublock.z_offset = record.z_offset;
    vert_ublock.z_scale = record.z_scale;
    vert_ublock.point_scale = pixel_scale;
    vert_ublock.far_clip = draw_drops_fragments_beyond_far_plane(record) ? 1.0f : 0.0f;
    vert_ublock.screen_width = screen_width;
    vert_ublock.screen_height = screen_height;
    // in the units of screen_width
    vert_ublock.viewport_x_offset = record.viewport_xy[0] * context.surface_downscale;
    vert_ublock.viewport_y_offset = record.viewport_xy[1] * context.surface_downscale;
    vert_ublock.viewport_x_scale = record.viewport_xy[2] * context.surface_downscale;
    vert_ublock.viewport_y_scale = record.viewport_xy[3] * context.surface_downscale;
    vert_ublock.units_per_pixel = units_per_pixel * context.surface_downscale;
    // the polygon mode is only for triangles
    const bool draws_corners = record.front_polygon_mode == SCE_GXM_POLYGON_MODE_TRIANGLE_POINT && type != SCE_GXM_PRIMITIVE_LINES && type != SCE_GXM_PRIMITIVE_POINTS;
    vert_ublock.corner_size = draws_corners ? static_cast<float>(record.line_width) * viewport_scale : 0.0f;

    if (context.info_blocks_stale || context.curr_vert_ublock.changed || memcmp(&context.prev_vert_ublock, &vert_ublock, sizeof(vert_ublock)) != 0) {
        const uint32_t size = shader::RenderVertUniformBlockExtended::get_size(0, context.curr_vert_ublock.texture_count, true);
        DkGpuAddr address;
        uint8_t *const block = uniform_ring.allocate(align(size, static_cast<uint32_t>(DK_UNIFORM_BUF_ALIGNMENT)), address);
        if (!block)
            return false;
        context.curr_vert_ublock.copy_to_std140(block);
        dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, shader::DEKO3D_RENDER_INFO_BINDING, address, size);
        memcpy(&context.prev_vert_ublock, &vert_ublock, sizeof(vert_ublock));
    }

    auto &frag_ublock = context.curr_frag_ublock.base_block;
    frag_ublock.writing_mask = record.writing_mask;
    frag_ublock.iterator_written_mask = static_cast<float>(vert_render_data->varying_location_mask);
    frag_ublock.use_raw_image = 0.0f;
    frag_ublock.res_multiplier = pixel_scale;
    if (context.lod_res_multiplier != state.res_multiplier) {
        context.lod_res_multiplier = state.res_multiplier;
        context.surface_lod = std::log2(context.lod_res_multiplier);
    }
    frag_ublock.surface_lod = context.surface_lod;

    frag_ublock.cast_sampler_mask = static_cast<float>(context.curr_frag_ublock.cast_sampler_bits);
    frag_ublock.cast_phase_mask = static_cast<float>(context.curr_frag_ublock.cast_phase_bits);
    frag_ublock.raw_cast_mask = static_cast<float>(context.curr_frag_ublock.raw_cast_bits);
    frag_ublock.inv_frag_width = 1.0f / static_cast<float>(context.render_target->width);
    frag_ublock.inv_frag_height = 1.0f / static_cast<float>(context.render_target->height);
    // Cast dimensions exclude the render target MSAA and downscale factors.
    frag_ublock.surface_res_multiplier = state.res_multiplier;

    if (context.info_blocks_stale || context.curr_frag_ublock.changed || memcmp(&context.prev_frag_ublock, &frag_ublock, sizeof(frag_ublock)) != 0) {
        const uint32_t size = shader::RenderFragUniformBlockExtended::get_size(0, context.curr_frag_ublock.texture_count, true);
        DkGpuAddr address;
        uint8_t *const block = uniform_ring.allocate(align(size, static_cast<uint32_t>(DK_UNIFORM_BUF_ALIGNMENT)), address);
        if (!block)
            return false;
        context.curr_frag_ublock.copy_to_std140(block);
        dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, shader::DEKO3D_RENDER_INFO_BINDING, address, size);
        memcpy(&context.prev_frag_ublock, &frag_ublock, sizeof(frag_ublock));
    }
    context.info_blocks_stale = false;

    if (context.vertex_uniform_data)
        dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, shader::DEKO3D_UNIFORM_BUFFER_BINDING, context.vertex_uniform_address, context.vertex_uniform_size);
    if (context.fragment_uniform_data)
        dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, shader::DEKO3D_UNIFORM_BUFFER_BINDING, context.fragment_uniform_address, context.fragment_uniform_size);
    if (vert_render_data->deko3d_buffers.storage)
        dkCmdBufBindStorageBuffers(cmd, DkStage_Vertex, shader::DEKO3D_STORAGE_BUFFER_BINDING, context.vertex_storage.data(), vert_render_data->deko3d_buffers.storage_count);
    if (frag_render_data->deko3d_buffers.storage)
        dkCmdBufBindStorageBuffers(cmd, DkStage_Fragment, shader::DEKO3D_STORAGE_BUFFER_BINDING, context.fragment_storage.data(), frag_render_data->deko3d_buffers.storage_count);

    const auto bind_textures = [&](DkStage stage, const std::array<DkResHandle, SCE_GXM_MAX_TEXTURE_UNITS> &units, uint16_t texture_count, bool &dirty, uint16_t &last_count) {
        if (!dirty && texture_count <= last_count)
            return;
        dirty = false;
        last_count = texture_count;
        if (texture_count == 0)
            return;
        std::array<DkResHandle, SCE_GXM_MAX_TEXTURE_UNITS> handles;
        for (uint16_t i = 0; i < texture_count; i++)
            handles[i] = units[i] ? units[i] : dkMakeTextureHandle(BLANK_IMAGE_SLOT, DEFAULT_SAMPLER_SLOT);
        dkCmdBufBindTextures(cmd, stage, 0, handles.data(), texture_count);
    };
    bind_textures(DkStage_Vertex, context.vertex_textures, vert_render_data->texture_count, context.vertex_textures_dirty, context.last_vertex_texture_count);
    bind_textures(DkStage_Fragment, context.fragment_textures, frag_render_data->texture_count, context.fragment_textures_dirty, context.last_fragment_texture_count);

    // vertices and indices are read in place when guest memory is imported, and copied otherwise
    const uint32_t index_size = (format == SCE_GXM_INDEX_FORMAT_U16) ? 2 : 4;
    const uint32_t index_bytes = static_cast<uint32_t>(count * index_size);
    void *const indices_ptr = indices.get(mem);

    index_address = state.get_matching_mapping(indices.address(), index_bytes);
#ifdef VITA3K_IDENTITY_MEMORY
    if (index_address && !state.guest_mirror.is_current(indices.address(), index_bytes)) {
        // Frequently rewritten pages are copied into the GPU-fenced ring so a later
        // frame cannot overwrite indices that an in-flight GPU frame is still reading.
        if (index_bytes <= state.rings[RING_INDEX].size() / 4 && state.guest_mirror.is_hot(indices.address(), index_bytes))
            index_address = 0;
        else
            state.clean_guest_range(indices_ptr, index_bytes);
    }
#else
    if (index_address)
        state.clean_guest_range(indices_ptr, index_bytes);
#endif
    if (!index_address) {
        uint8_t *const copy = state.rings[RING_INDEX].allocate(index_bytes, index_address);
        if (!copy)
            return false;
        memcpy(copy, indices_ptr, index_bytes);
    }

    const VertexInput &input = pipeline.input;
    uint32_t min_vertex = 0;
    uint32_t max_vertex = 0;
    bool has_vertex_range = false;

    std::array<DkBufExtents, DK_MAX_VERTEX_BUFFERS> extents{};
    for (uint32_t buffer = 0; buffer < input.buffer_count; buffer++) {
        const uint32_t stream_index = input.buffer_stream[buffer];
        const GXMStreamInfo &stream = record.vertex_streams[stream_index];
        if (!stream.data)
            continue;

        const SceGxmVertexStream &gxm_stream = gxm_vertex_program.streams[stream_index];
        const bool instanced = gxm::is_stream_instancing(SceGxmIndexSource(gxm_stream.indexSource));
        const bool indexed = !instanced && gxm_stream.stride != 0;
        if (indexed && !has_vertex_range) {
            // the vertices are fetched at index + base_vertex
            const IndexRange range = index_range_of(indices_ptr, count, format);
            min_vertex = static_cast<uint32_t>(std::max<int64_t>(int64_t{ range.lowest } + base_vertex, 0));
            max_vertex = range.highest + static_cast<uint32_t>(std::max(base_vertex, 0));
            has_vertex_range = true;
        }
        const uint64_t records = gxm_stream.stride == 0 ? 1 : instanced ? instance_count
                                                                        : uint64_t(max_vertex) + 1;
        const uint32_t record_size = input.stream_record_size[stream_index] - std::min(input.stream_record_size[stream_index], input.buffer_offset[buffer]);
        const uint64_t needed = (records - 1) * gxm_stream.stride + record_size;
        const Address base = stream.data.address() + input.buffer_offset[buffer];
        if (records == 0 || needed == 0 || needed > UINT32_MAX || !is_valid_addr_range_size(mem, base, static_cast<uint32_t>(needed))) {
            LOG_ERROR_ONCE("Invalid vertex stream span");
            return false;
        }

        const uint32_t size = static_cast<uint32_t>(needed);
        // Many draws share one buffer, each with its own vertices. Only those of the draw are brought up to date or
        // copied: a draw would otherwise copy the buffer from its start when a page of it is written to often.
        const uint32_t first = (indexed && record_size != 0) ? min_vertex * gxm_stream.stride : 0;
        const Address read_base = base + first;
        const uint32_t read_size = size - first;
        Ring &ring = state.rings[RING_VERTEX];
        DkGpuAddr address = state.get_matching_mapping(base, size);
#ifdef VITA3K_IDENTITY_MEMORY
        if (address && !state.guest_mirror.is_current(read_base, read_size)) {
            if (size <= ring.size() / 4 && state.guest_mirror.is_hot(read_base, read_size))
                address = 0;
            else
                state.clean_guest_range(Ptr<uint8_t>(read_base).get(mem), read_size);
        }
#else
        if (address)
            state.clean_guest_range(Ptr<uint8_t>(read_base).get(mem), read_size);
#endif
        if (!address) {
            // The buffer is bound where vertex 0 would be, and that address has to be in the ring too. The game can
            // write other indices at any time: a vertex below the first one must not be outside the memory of the GPU.
            const uint32_t skipped = (uint64_t{ size } + ring.alignment <= ring.size()) ? first : 0;
            const Address copy_base = base + skipped;
            const uint32_t copy_size = size - skipped;
            // at the same place in a line of the ring as in guest memory
            const uint32_t lead = copy_base % ring.alignment;
            uint8_t *const copy = ring.allocate(lead + copy_size, address, skipped - std::min(skipped, lead));
            if (!copy)
                return false;
            memcpy(copy + lead, Ptr<const uint8_t>(copy_base).get(mem), copy_size);
            address = address + lead - skipped;
        }
        extents[buffer] = { address, size };
    }

    if (input.buffer_count)
        dkCmdBufBindVtxBuffers(cmd, 0, extents.data(), input.buffer_count);
    return true;
}

void draw(DKContext &context, SceGxmPrimitiveType type, SceGxmIndexFormat format,
    Ptr<void> indices, size_t count, uint32_t instance_count, MemState &mem, const Config &config, int32_t base_vertex) {
    DKState &state = context.state;
    GxmRecordState &record = context.record;
    const SceGxmFragmentProgram &gxm_fragment_program = *record.fragment_program.get(mem);
    // Without a mask attachment, mask updates would overwrite the color surface.
    if (gxm_fragment_program.is_maskupdate && !(state.features.use_mask_bit && context.render_target->get_mask()))
        return;

    state.hold_draw_data();

    context.check_for_macroblock_change(true);

    const bool maskupdate = gxm_fragment_program.is_maskupdate;

    if (context.in_renderpass && context.in_maskupdate_pass != maskupdate)
        context.stop_render_pass();

    if (!context.in_renderpass)
        context.start_render_pass(maskupdate);

    // a draw whose color nothing observes and which leaves depth, stencil and guest memory untouched has no effect,
    // unless it counts samples for a visibility query (the pass is started above so the scene still clears)
    if (record.skip_color_output && !may_write_depth_stencil(record) && !may_store_to_memory(record, mem)
        && !(context.current_visibility_buffer != nullptr && context.current_query_idx != -1)) {
        finish_draw(context);
        return;
    }

    const uint32_t index_size = (format == SCE_GXM_INDEX_FORMAT_U16) ? 2 : 4;
    if (count == 0 || !indices.get(mem) || !is_valid_addr_range_size(mem, indices.address(), static_cast<uint32_t>(count * index_size))) {
        finish_draw(context);
        return;
    }

    // making room in a ring can submit the list, the state is then recorded again in the new one
    DkGpuAddr index_address = 0;
    bool prepared = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        const uint64_t list = state.queue_state_generation;
        prepared = prepare_draw(context, type, format, indices, count, instance_count, mem, base_vertex, index_address);
        if (!prepared || state.queue_state_generation == list)
            break;
        prepared = false;
    }
    if (!prepared) {
        finish_draw(context);
        return;
    }

    const DkCmdBuf cmd = state.cmd;
    const Pipeline &pipeline = *context.current_pipeline;

    if (!maskupdate && context.current_visibility_buffer != nullptr && context.current_query_idx != -1 && !context.is_in_query)
        context.begin_visibility_query();

    state.draw_barrier();
    const ShaderProgram &vertex_data = *record.vertex_program.get(mem)->renderer_data;
    const ShaderProgram &fragment_data = *gxm_fragment_program.renderer_data;
    const bool stores = vertex_data.buffer_store || fragment_data.buffer_store;
    const bool reads_changed_storage = state.storage_changed && (vertex_data.deko3d_buffers.storage || fragment_data.deko3d_buffers.storage);
    if (stores || state.memory_stores_pending || reads_changed_storage) {
        // The shaders can still have old data cached. What a program stores is also ordered with the draws around it.
        dkCmdBufBarrier(cmd, stores || state.memory_stores_pending ? DkBarrier_Primitives : DkBarrier_None, DkInvalidateFlags_Shader);
        state.memory_stores_pending = stores;
        state.storage_changed = false;
        state.invalidated_clean = state.clean_count;
    }
    state.pending_cpu_read |= stores;
    // the color the program reads is its own target: the draws before must have reached it
    const bool reads_color = pipeline.reads_color && !record.skip_color_output;
    if (reads_color)
        dkCmdBufBarrier(cmd, DkBarrier_Tiles, DkInvalidateFlags_Image);

    dkCmdBufBindIdxBuffer(cmd, translate_index_format(format), index_address);
    // also between the overlapping triangles of the draw
    OverlapCutter::Part last_part{ 0, static_cast<uint32_t>(count) };
    if (reads_color && instance_count == 1) {
        const std::span<const OverlapCutter::Part> parts = context.overlap_cutter.cut_draw(record, mem, indices.get(mem), type, format, static_cast<uint32_t>(count), base_vertex);
        for (const OverlapCutter::Part &part : parts.first(parts.size() - 1)) {
            dkCmdBufDrawIndexed(cmd, translate_primitive(type), part.index_count, 1, part.first_index, base_vertex, 0);
            dkCmdBufBarrier(cmd, DkBarrier_Tiles, DkInvalidateFlags_Image);
        }
        last_part = parts.back();
    }
    dkCmdBufDrawIndexed(cmd, translate_primitive(type), last_part.index_count, instance_count, last_part.first_index, base_vertex, 0);

    if (maskupdate && instance_count && record.writing_mask < 0.5f)
        context.render_target->mask_may_reject = true;
    if (instance_count) {
        record_draw_rect(context);
        context.scene_has_unsynced_color_draw = true;
        context.draw_sequence++;
        if (record.front_depth_write_mode == SCE_GXM_DEPTH_WRITE_ENABLED)
            context.scene_wrote_depth = true;
    }

    finish_draw(context);
}

} // namespace renderer::deko3d
