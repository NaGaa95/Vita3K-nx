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

#include <renderer/vulkan/functions.h>

#include <renderer/vulkan/gxm_to_vulkan.h>

#include <gxm/functions.h>
#include <renderer/functions.h>

#include <util/log.h>

#include <cmath>

namespace renderer::vulkan {

void sync_clipping(VKContext &context) {
    if (!context.render_target)
        return;

    const float res_multiplier = context.state.res_multiplier * context.surface_downscale;

    const int scissor_x = context.record.region_clip_min.x;
    const int scissor_y = context.record.region_clip_min.y;

    const unsigned int scissor_w = std::max(context.record.region_clip_max.x - context.record.region_clip_min.x + 1, 0);
    const unsigned int scissor_h = std::max(context.record.region_clip_max.y - context.record.region_clip_min.y + 1, 0);

    switch (context.record.region_clip_mode) {
    case SCE_GXM_REGION_CLIP_NONE:
        // make the scissor the size of the framebuffer
        context.scissor = vk::Rect2D{ { 0, 0 }, { context.render_target->width, context.render_target->height } };
        break;
    // a PS Vita draws only inside the region, whole tiles of it, whichever mode is not NONE
    case SCE_GXM_REGION_CLIP_ALL:
    case SCE_GXM_REGION_CLIP_OUTSIDE:
    case SCE_GXM_REGION_CLIP_INSIDE:
        context.scissor = vk::Rect2D{
            { static_cast<int32_t>(scissor_x * res_multiplier), static_cast<int32_t>(scissor_y * res_multiplier) },
            { static_cast<uint32_t>(scissor_w * res_multiplier), static_cast<uint32_t>(scissor_h * res_multiplier) }
        };
        break;
    }

    // Vulkan does not allow the offset to be negative
    if (context.scissor.offset.x < 0) {
        context.scissor.extent.width = std::max(context.scissor.extent.width - context.scissor.offset.x, 0U);
        context.scissor.offset.x = 0;
    }

    if (context.scissor.offset.y < 0) {
        context.scissor.extent.height = std::max(context.scissor.extent.height - context.scissor.offset.y, 0U);
        context.scissor.offset.y = 0;
    }

    if (!context.is_recording)
        return;

    context.render_cmd.setScissor(0, context.scissor);
    context.scissor_set = context.scissor;
}

void sync_stencil_func(VKContext &context, const bool is_back) {
    if (!context.is_recording)
        return;

    vk::StencilFaceFlags face;
    GxmStencilStateValues *state;
    if (context.record.two_sided == SCE_GXM_TWO_SIDED_DISABLED) {
        // the back state is not used when two sided is disabled
        if (is_back)
            return;

        face = vk::StencilFaceFlagBits::eFrontAndBack;
        state = &context.record.front_stencil_state_values;
    } else {
        face = is_back ? vk::StencilFaceFlagBits::eBack : vk::StencilFaceFlagBits::eFront;
        state = is_back ? &context.record.back_stencil_state_values : &context.record.front_stencil_state_values;
    }

    context.render_cmd.setStencilCompareMask(face, state->compare_mask);
    context.render_cmd.setStencilReference(face, state->ref);
    context.render_cmd.setStencilWriteMask(face, state->write_mask);
}

void sync_depth_bias(VKContext &context) {
    if (!context.is_recording)
        return;

    // The slope factor applies per raster pixel: at a higher resolution each
    // pixel spans less depth, so it scales with the resolution the surface is
    // drawn at (as the scissor does). From Vita3K-Plus (nckstwrt).
    const float raster_scale = context.state.res_multiplier * context.surface_downscale;
    context.render_cmd.setDepthBias(static_cast<float>(context.record.depth_bias_unit), 0.0, static_cast<float>(context.record.depth_bias_slope) * raster_scale);
}

// clears must stay inside the render area, which the framebuffer can make smaller than the render target
static vk::Rect2D framebuffer_rect(const VKContext &context) {
    vk::Extent2D extent{ context.render_target->width, context.render_target->height };
    if (context.current_framebuffer_extent.width) {
        extent.width = std::min(extent.width, context.current_framebuffer_extent.width);
        extent.height = std::min(extent.height, context.current_framebuffer_extent.height);
    }
    return { { 0, 0 }, extent };
}

void sync_depth_data(VKContext &context) {
    if (context.record.depth_stencil_surface.force_load)
        return;

    vk::ClearDepthStencilValue clear_value{
        .depth = context.record.depth_stencil_surface.background_depth
    };
    vk::ClearAttachment clear_attachment{
        .aspectMask = vk::ImageAspectFlagBits::eDepth,
        .clearValue = { .depthStencil = clear_value }
    };
    vk::ClearRect clear_rect{
        .rect = framebuffer_rect(context),
        .baseArrayLayer = 0,
        .layerCount = 1
    };
    context.render_cmd.clearAttachments(clear_attachment, clear_rect);
}

void sync_stencil_data(VKContext &context, const MemState &mem) {
    if (context.record.depth_stencil_surface.force_load)
        return;

    vk::ClearDepthStencilValue clear_value{
        .stencil = context.record.depth_stencil_surface.stencil
    };
    vk::ClearAttachment clear_attachment{
        .aspectMask = vk::ImageAspectFlagBits::eStencil,
        .clearValue = { .depthStencil = clear_value }
    };
    vk::ClearRect clear_rect{
        .rect = framebuffer_rect(context),
        .baseArrayLayer = 0,
        .layerCount = 1
    };
    context.render_cmd.clearAttachments(clear_attachment, clear_rect);
}

void sync_point_line_width(VKContext &context, const bool is_front) {
    if (!context.is_recording)
        return;

    if (is_front && context.state.physical_device_features.wideLines) {
        const float raster_scale = context.state.res_multiplier * context.surface_downscale;
        const float extra = (raster_scale >= 2.0f) ? std::floor(0.5f * raster_scale) : 0.0f;
        context.render_cmd.setLineWidth(context.record.line_width * raster_scale + extra);
    }
}

void sync_draw_viewport(VKContext &context, const bool is_line_draw, const float guard_band) {
    if (context.line_viewport_offset == is_line_draw && context.viewport_growth == guard_band)
        return;

    vk::Viewport vp = context.viewport;
    vp.x -= vp.width * (guard_band - 1.0f) * 0.5f;
    vp.y -= vp.height * (guard_band - 1.0f) * 0.5f;
    vp.width *= guard_band;
    vp.height *= guard_band;
    // Match SGX543's top-left line expansion ([p - w/2, p + w/2)) against Vulkan's
    // diamond-exit rule by shifting line draws -0.25 guest pixels in window space.
    if (is_line_draw) {
        const float delta = -0.25f * context.state.res_multiplier * context.surface_downscale;
        vp.x += delta;
        vp.y += delta;
    }
    context.render_cmd.setViewport(0, vp);
    context.line_viewport_offset = is_line_draw;
    context.viewport_growth = guard_band;
}

void sync_viewport_flat(VKContext &context) {
    context.viewport_is_flat = true;
    context.viewport = vk::Viewport{
        .x = 0.0f,
        .y = 0.0f,
        .width = static_cast<float>(context.render_target->width),
        .height = static_cast<float>(context.render_target->height),
        .minDepth = 0.0f,
        .maxDepth = 1.0f
    };

    if (!context.is_recording)
        return;
    context.render_cmd.setViewport(0, context.viewport);
    context.line_viewport_offset = false;
    context.viewport_growth = 1.0f;
}

static void apply_viewport_real(VKContext &context) {
    const float xScale = context.viewport_x_scale;
    const float yScale = context.viewport_y_scale;

    const float w = std::abs(2 * xScale);
    const float h = 2 * yScale;
    const float x = context.viewport_x_offset - std::abs(xScale);
    const float y = context.viewport_y_offset - yScale;

    const float res_multiplier = context.state.res_multiplier * context.surface_downscale;

    // https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VkViewport.html
    // https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#vertexpostproc-viewport
    // on gxm: x_f = xOffset + xScale * (x / w)
    // on vulkan: x_f = (x + width/2) + width/2 * (x / w)
    // the depth viewport is applied directly in the shader
    context.viewport = vk::Viewport{
        .x = x * res_multiplier,
        .y = y * res_multiplier,
        .width = w * res_multiplier,
        .height = h * res_multiplier,
        .minDepth = 0.0f,
        .maxDepth = 1.0f
    };

    if (!context.is_recording)
        return;
    context.render_cmd.setViewport(0, context.viewport);
    context.line_viewport_offset = false;
    context.viewport_growth = 1.0f;
}

void sync_viewport_real(VKContext &context, const float xOffset, const float yOffset, const float zOffset,
    const float xScale, const float yScale, const float zScale) {
    context.viewport_is_flat = false;
    context.viewport_x_offset = xOffset;
    context.viewport_y_offset = yOffset;
    context.viewport_x_scale = xScale;
    context.viewport_y_scale = yScale;

    apply_viewport_real(context);
}

// Unchanged guest viewport and clip values are not resent when the scene scale changes.
void refresh_viewport_and_clipping(VKContext &context) {
    if (context.viewport_is_flat)
        sync_viewport_flat(context);
    else
        apply_viewport_real(context);
    sync_clipping(context);
    sync_point_line_width(context, true);
}

void sync_visibility_buffer(VKContext &context, Ptr<uint32_t> buffer, uint32_t stride) {
    context.end_visibility_query();
    if (!buffer) {
        context.current_visibility_buffer = nullptr;
        return;
    }

    auto ite = context.visibility_buffers.find(buffer.address());
    if (ite == context.visibility_buffers.end()) {
        context.visibility_buffers[buffer.address()] = { buffer.address(), nullptr, 0, static_cast<uint32_t>(stride / sizeof(uint32_t)) };
        ite = context.visibility_buffers.find(buffer.address());

        std::tie(ite->second.gpu_buffer, ite->second.buffer_offset) = context.state.get_matching_mapping(buffer.cast<void>());
        ite->second.result_scenes.resize(std::max(ite->second.size, 1U));
    }

    context.current_visibility_buffer = &ite->second;
}

void sync_visibility_index(VKContext &context, bool enable, uint32_t index, bool is_increment) {
    if (context.current_visibility_buffer == nullptr) {
        context.current_query_idx = enable ? index : -1;
        context.is_query_op_increment = is_increment;
        return;
    }

    if (index >= context.current_visibility_buffer->size) {
        LOG_WARN_ONCE("Using visibility index {} which is too big for the buffer", index);
        index = 0;
    }

    if (!enable) {
        context.end_visibility_query();

        context.current_query_idx = -1;
        return;
    }

    if (context.current_query_idx != index || context.is_query_op_increment != is_increment)
        context.end_visibility_query();
    context.current_query_idx = index;
    context.is_query_op_increment = is_increment;
}

void refresh_pipeline(VKContext &context) {
    context.refresh_pipeline = true;
}

} // namespace renderer::vulkan
