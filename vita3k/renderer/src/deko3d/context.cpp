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
#include <mem/functions.h>
#include <renderer/color_store.h>
#include <renderer/functions.h>
#include <shader/spirv_recompiler.h>
#include <util/log.h>

#include <switch.h>

#include <algorithm>
#include <cmath>

namespace renderer::deko3d {

// {counter, timestamp}
constexpr uint32_t REPORT_SIZE = 16;
constexpr uint32_t QUERY_REPORTS_SIZE = 2 * REPORT_SIZE;

// the next draw binds the targets of the scene again
static void clear_mask(DKContext &context, const float value) {
    DKRenderTarget &rt = *context.render_target;
    rt.mask_clear_pending = false;
    const Image *const mask = rt.get_mask();
    if (!mask)
        return;
    const DkCmdBuf cmd = context.state.cmd;

    if (context.in_renderpass)
        context.stop_render_pass();

    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
    const DkImageView mask_view = mask->view();
    dkCmdBufBindRenderTarget(cmd, &mask_view, nullptr);
    // a clear is clipped by the scissor
    const DkScissor whole{ 0, 0, mask->width, mask->height };
    dkCmdBufSetScissors(cmd, 0, &whole, 1);
    context.scissor_dirty = true;
    context.state.draw_barrier();
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, value, value, value, value);
}

void set_context(DKContext &context, MemState &mem, DKRenderTarget *rt, const FeatureState &features) {
    DKState &state = context.state;

    state.surface_cache.resolve_ds_scene_end(context.scene_wrote_depth);
    context.scene_wrote_depth = false;
    context.scene_has_unsynced_color_draw = false;
    context.draw_rect_x0 = INT32_MAX;
    context.draw_rect_y0 = INT32_MAX;
    context.draw_rect_x1 = 0;
    context.draw_rect_y1 = 0;
    context.small_draw_x0 = INT32_MAX;
    context.small_draw_y0 = INT32_MAX;
    context.small_draw_x1 = 0;
    context.small_draw_y1 = 0;

    if (context.in_renderpass)
        context.stop_render_pass();

    context.render_target = rt;
    context.scene_timestamp++;
    context.gxm_scene_id++;

    SceGxmColorSurface *color_surface_fin = &context.record.color_surface;
    // set these values for the pipeline cache
    context.record.color_base_format = get_image_format(color_surface_fin->colorFormat);
    context.record.is_gamma_corrected = static_cast<bool>(color_surface_fin->gamma);

    if (color_surface_fin->data.address() == 0) {
        color_surface_fin = nullptr;

        // set back default values
        context.record.color_surface.downscale = static_cast<bool>(rt->multisample_mode);
        context.record.is_gamma_corrected = false;
        context.record.is_maskupdate = false;
        context.record.color_base_format = SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8;
    }

    rt->width = rt->base_width;
    rt->height = rt->base_height;
    if (rt->multisample_mode && !context.record.color_surface.downscale) {
        // using MSAA without downscaling, emulate this as best as we can by multiplying the width and height of the render target by 2
        rt->width *= 2;
        rt->height *= 2;
    }

    // Downscaled surfaces use half the target extent, viewport and clip coordinates.
    const float previous_downscale = context.surface_downscale;
    context.surface_downscale = 1.0f;
    if (color_surface_fin != nullptr && context.record.color_surface.downscale
        && color_surface_fin->width > 0 && color_surface_fin->height > 0) {
        const uint32_t color_width = static_cast<uint32_t>(color_surface_fin->width * state.res_multiplier);
        const uint32_t color_height = static_cast<uint32_t>(color_surface_fin->height * state.res_multiplier);
        if (color_width > 0 && color_height > 0
            && rt->base_width >= color_width * 2 && rt->base_height >= color_height * 2) {
            context.surface_downscale = 0.5f;
            rt->width /= 2;
            rt->height /= 2;
        }
    }
    if (context.surface_downscale != previous_downscale)
        refresh_viewport_and_clipping(context);

    SceGxmDepthStencilSurface *ds_surface_fin = &context.record.depth_stencil_surface;
    if (!ds_surface_fin->depth_data && !ds_surface_fin->stencil_data)
        ds_surface_fin = nullptr;

    state.surface_cache.set_render_target(rt);

    context.start_recording();

    if (features.use_mask_bit) {
        rt->mask_may_reject = !context.record.depth_stencil_surface.mask;
        // few games update the mask, the ones are only written when needed
        rt->mask_clear_pending = !rt->mask_may_reject;
        if (rt->mask_may_reject)
            clear_mask(context, 0.0f);
    }

    bool force_load = context.record.depth_stencil_surface.force_load;
    if (ds_surface_fin == nullptr) {
        // no memory backing the depth stencil
        force_load = false;
    }

    bool depth_load = force_load;
    const bool stencil_load = force_load;
    if (ds_surface_fin != nullptr) {
        const bool game_stores = context.record.depth_stencil_surface.force_store;
        const bool depth_content_valid = state.surface_cache.begin_ds_scene_depth_check(
            *ds_surface_fin, game_stores, context.record.color_surface.data.address());
        if (game_stores && !depth_content_valid)
            depth_load = false;
    }
    // what is not loaded is cleared to the background value
    context.clear_depth = !depth_load;
    context.clear_stencil = !stencil_load;

    SurfaceRetrieveResult color_result;
    SurfaceRetrieveResult ds_result;
    state.surface_cache.retrieve_scene_targets(mem, color_surface_fin, ds_surface_fin, color_result, ds_result,
        context.current_fb_width, context.current_fb_height);
    context.current_color_image = color_result.image;
    context.current_color_format = color_result.format;
    context.current_color_slot = color_result.slot;
    context.current_raw_color_slot = color_result.raw_slot;
    context.raw_color_bound = false;
    context.current_ds_image = ds_result.image;

    // make sure we are not keeping any texture from the previous pass
    // (textures can be still bound even though they are not used)
    context.vertex_textures.fill(0);
    context.fragment_textures.fill(0);
    context.vertex_textures_dirty = true;
    context.fragment_textures_dirty = true;

    context.is_first_scene_draw = true;
    context.initialized_macroblocks = 0;
    context.last_macroblock_x = ~0;
    context.last_macroblock_y = ~0;
    context.ignore_macroblock = false;
}

void DKContext::start_recording() {
    if (is_recording) {
        LOG_ERROR("Attempt to start recording while already recording");
        return;
    }

    is_recording = true;
}

void DKContext::bind_targets() {
    const DkCmdBuf cmd = state.cmd;
    if (in_maskupdate_pass) {
        const DkImageView mask_view = render_target->mask.view();
        dkCmdBufBindRenderTarget(cmd, &mask_view, nullptr);
    } else {
        DkImageView color_view = current_color_image->view();
        color_view.format = raw_color_bound ? DkImageFormat_RGBA16_Uint : current_color_format;
        const DkImageView ds_view = current_ds_image ? current_ds_image->view() : DkImageView{};
        dkCmdBufBindRenderTarget(cmd, &color_view, current_ds_image ? &ds_view : nullptr);
    }

    // for programs that read the color back or test the mask
    const DkResHandle handles[2] = {
        dkMakeTextureHandle(raw_color_bound ? current_raw_color_slot : current_color_slot, NEAREST_SAMPLER_SLOT),
        dkMakeTextureHandle(render_target->mask.slot, NEAREST_SAMPLER_SLOT)
    };
    dkCmdBufBindTextures(cmd, DkStage_Fragment, shader::DEKO3D_COLOR_ATTACHMENT_TEXTURE_SLOT, handles, 2);
}

void DKContext::start_render_pass(bool maskupdate) {
    if (in_renderpass) {
        LOG_ERROR("Starting render pass while already in render pass");
        return;
    }

    if (!is_recording)
        start_recording();

    if (maskupdate && render_target->mask_clear_pending)
        clear_mask(*this, 1.0f);

    const DkCmdBuf cmd = state.cmd;
    // the targets can have been textures before, and the other way round
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);

    in_maskupdate_pass = maskupdate;
    bind_targets();

    if (!maskupdate) {
        // clear what is not loaded before the first draw of the scene, or of each macroblock if it has them
        // a smaller scene leaves the rest of its images as it is
        const auto [drawn_width, drawn_height] = get_drawn_size();
        const float scale = state.res_multiplier * surface_downscale;
        DkScissor area{ 0, 0,
            std::min<uint32_t>(render_target->width, static_cast<uint32_t>(std::ceil(drawn_width * scale))),
            std::min<uint32_t>(render_target->height, static_cast<uint32_t>(std::ceil(drawn_height * scale))) };
        bool clear = is_first_scene_draw;
        if (state.features.use_mask_bit && render_target->has_macroblock_sync && !ignore_macroblock) {
            const uint16_t macroblock_bit = 1U << (last_macroblock_x + 4 * last_macroblock_y);
            clear = (initialized_macroblocks & macroblock_bit) == 0;
            initialized_macroblocks |= macroblock_bit;
            area = DkScissor{
                static_cast<uint32_t>(last_macroblock_x) * render_target->macroblock_width,
                static_cast<uint32_t>(last_macroblock_y) * render_target->macroblock_height,
                render_target->macroblock_width, render_target->macroblock_height
            };
        }
        is_first_scene_draw = false;

        // Zero width means no framebuffer; it can otherwise be smaller than the target.
        if (current_fb_width != 0) {
            area.width = std::min(area.width, current_fb_width - std::min(current_fb_width, area.x));
            area.height = std::min(area.height, current_fb_height - std::min(current_fb_height, area.y));
        }

        if (clear && (clear_depth || clear_stencil) && area.width && area.height) {
            dkCmdBufSetScissors(cmd, 0, &area, 1);
            scissor_dirty = true;
            // the stencil clear follows the write mask
            dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, 0xFF, 0, 0xFF);
            stencil_dirty = true;
            state.draw_barrier();
            dkCmdBufClearDepthStencil(cmd, clear_depth, record.depth_stencil_surface.background_depth,
                clear_stencil ? 0xFF : 0, record.depth_stencil_surface.stencil);
        }
    }

    refresh_pipeline = true;
    in_renderpass = true;
}

void DKContext::stop_render_pass() {
    if (!in_renderpass) {
        LOG_ERROR("Stopping render pass while not in render pass");
        return;
    }

    end_visibility_query();

    in_renderpass = false;
    in_maskupdate_pass = false;
}

void DKContext::begin_visibility_query() {
    // the index can have been set before the buffer
    const uint32_t index = static_cast<uint32_t>(current_query_idx) < current_visibility_buffer->size ? current_query_idx : 0;

    DkGpuAddr report_address;
    const uint8_t *const reports = state.rings[RING_READBACK].allocate(QUERY_REPORTS_SIZE, report_address);
    if (!reports)
        return;

    // a split scene can have written this entry already
    const bool accumulate = current_visibility_buffer->result_scenes[index] == gxm_scene_id;
    current_visibility_buffer->result_scenes[index] = gxm_scene_id;
    visibility_queries.push_back({ static_cast<Address>(current_visibility_buffer->address + index * sizeof(uint32_t)),
        is_query_op_increment, accumulate, report_address, reinterpret_cast<const uint64_t *>(reports) });

    // the counter is never reset, a query is the difference of two reports
    dkCmdBufReportCounter(state.cmd, DkCounter_SamplesPassed, report_address);
    state.pending_cpu_read = true;
    is_in_query = true;
}

void DKContext::end_visibility_query() {
    if (!is_in_query)
        return;

    dkCmdBufReportCounter(state.cmd, DkCounter_SamplesPassed, visibility_queries.back().report_address + REPORT_SIZE);
    is_in_query = false;
}

// on the completion thread
static void resolve_visibility(const MemState &mem, const std::vector<VisibilityQuery> &queries) {
    for (const VisibilityQuery &query : queries) {
        armDCacheFlush(const_cast<uint64_t *>(query.reports), QUERY_REPORTS_SIZE);
        const uint64_t samples = query.reports[2] - query.reports[0];

        uint32_t *const entry = Ptr<uint32_t>(query.address).get(mem);
        if (!entry || !is_valid_addr_range_size(mem, query.address, sizeof(uint32_t)))
            continue;

        const uint32_t previous = query.accumulate ? *entry : 0;
        if (query.increment)
            *entry = previous + static_cast<uint32_t>(samples);
        else
            *entry = samples ? 1 : previous;
    }
}

void DKState::end_scene(renderer::Context &scene_context, MemState &mem, const SurfaceDesc &surface, bool store, bool watch_reads) {
    DKContext &context = static_cast<DKContext &>(scene_context);
    if (context.is_recording)
        context.stop_recording();
}

void DKContext::stop_recording(bool submit) {
    if (!is_recording) {
        LOG_ERROR("Stopping recording while not recording");
        return;
    }

    // the depth and stencil are cleared even if nothing was drawn
    if (is_first_scene_draw && (clear_depth || clear_stencil) && current_ds_image && current_ds_image != &render_target->depthstencil) {
        if (in_renderpass)
            stop_render_pass();
        // no macroblock is selected without draws, clear the whole target
        const bool previous_ignore_macroblock = ignore_macroblock;
        if (last_macroblock_x == static_cast<uint16_t>(~0))
            ignore_macroblock = true;
        start_render_pass(false);
        ignore_macroblock = previous_ignore_macroblock;
    }

    if (in_renderpass)
        stop_render_pass();

    state.surface_cache.note_scene_draw_rect(draw_rect_x0, draw_rect_y0, draw_rect_x1, draw_rect_y1);
    ColorSurfaceCacheInfo *surface_info = nullptr;
    BufferSyncRequest surface_copy{};
    if (!state.disable_surface_sync && submit)
        surface_info = state.surface_cache.perform_surface_sync(surface_copy, true);
    if (surface_info)
        scene_has_unsynced_color_draw = false;

    is_recording = false;

    // an interrupted scene goes on in new lists, so that surface copies see what was drawn so far
    if (!submit) {
        state.queue_commands();
        return;
    }

    state.push_fence_wait(state.submit());

    if (!visibility_queries.empty()) {
        const auto [first, last] = std::ranges::minmax_element(visibility_queries, {}, &VisibilityQuery::address);
        const Address begin = first->address;
        const Address end = last->address + sizeof(uint32_t);
        state.completions.push(HostWork{ [&mem = mem, queries = std::move(visibility_queries)]() { resolve_visibility(mem, queries); }, begin, end });
        visibility_queries.clear();
    }

    std::optional<HostWork> surface_work;
    if (surface_info)
        surface_work = state.surface_cache.surface_sync_work(*surface_info, surface_copy);
    if (surface_work && surface_info->need_post_surface_sync && surface_info->sync_rect_only) {
        // The game does not wait for the conversion of small passes, it reads that memory now and then
        state.late_work.push_back(std::move(*surface_work));
        state.late_work.push_back(state.readback_done_work());
    } else {
        if (surface_work)
            state.completions.push(std::move(*surface_work));
        state.release_readback();
    }
}

void DKContext::check_for_macroblock_change(bool is_draw) {
    if (!render_target->has_macroblock_sync)
        return;

    if (!ignore_macroblock && (scissor.width > render_target->macroblock_width || scissor.height > render_target->macroblock_height)) {
        // flower does not specify a scissor adapted to the current macroblock
        // so fallback to the slow path (one pass per draw, can't really do better)
        ignore_macroblock = true;
    }

    // use the scissor to know in which macroblock we are
    const uint16_t curr_macroblock_x = scissor.x / render_target->macroblock_width;
    const uint16_t curr_macroblock_y = scissor.y / render_target->macroblock_height;

    if ((ignore_macroblock && is_draw) || curr_macroblock_x != last_macroblock_x || curr_macroblock_y != last_macroblock_y) {
        // we changed the current macroblock, restart the pass
        last_macroblock_x = curr_macroblock_x;
        last_macroblock_y = curr_macroblock_y;

        if (in_renderpass) {
            if (state.features.use_texture_viewport) {
                // no need to copy the texture after this pass
                stop_render_pass();
            } else {
                stop_recording(false);
                start_recording();
                scene_timestamp++;
            }
        }
    }
}

void mid_scene_flush(DKContext &context, const SceGxmNotification notification) {
    // two cases :
    // notification.addr is 0: this means that the mid scene flush must be used as a barrier
    // notification.addr is not 0: this means the app is waiting for this part to be finished to re-use the resources
    if (context.in_renderpass)
        context.stop_render_pass();

    dkCmdBufBarrier(context.state.cmd, DkBarrier_Primitives, 0);

    // a notification waits for this part of the scene
    context.stop_recording(notification.address.address() != 0);
    context.start_recording();
    context.scene_timestamp++;
}

} // namespace renderer::deko3d
