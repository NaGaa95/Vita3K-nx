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

#include <gxm/functions.h>
#include <renderer/functions.h>
#include <util/log.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace renderer::deko3d {

// The queue keeps this state between command lists, flush_dynamic_state records what changed

void sync_clipping(DKContext &context) {
    if (!context.render_target)
        return;

    const float res_multiplier = context.state.res_multiplier * context.surface_downscale;

    const int scissor_x = context.record.region_clip_min.x;
    const int scissor_y = context.record.region_clip_min.y;

    const unsigned int scissor_w = std::max(context.record.region_clip_max.x - context.record.region_clip_min.x + 1, 0);
    const unsigned int scissor_h = std::max(context.record.region_clip_max.y - context.record.region_clip_min.y + 1, 0);

    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = context.render_target->width;
    uint32_t height = context.render_target->height;

    switch (context.record.region_clip_mode) {
    case SCE_GXM_REGION_CLIP_NONE:
        // make the scissor the size of the framebuffer
        break;
    // a PS Vita draws only inside the region, whole tiles of it, whichever mode is not NONE
    case SCE_GXM_REGION_CLIP_ALL:
    case SCE_GXM_REGION_CLIP_OUTSIDE:
    case SCE_GXM_REGION_CLIP_INSIDE:
        x = static_cast<int32_t>(scissor_x * res_multiplier);
        y = static_cast<int32_t>(scissor_y * res_multiplier);
        width = static_cast<uint32_t>(scissor_w * res_multiplier);
        height = static_cast<uint32_t>(scissor_h * res_multiplier);
        break;
    }

    // the offset cannot be negative
    if (x < 0) {
        width = static_cast<uint32_t>(std::max<int64_t>(static_cast<int64_t>(width) + x, 0));
        x = 0;
    }
    if (y < 0) {
        height = static_cast<uint32_t>(std::max<int64_t>(static_cast<int64_t>(height) + y, 0));
        y = 0;
    }

    context.scissor = DkScissor{ static_cast<uint32_t>(x), static_cast<uint32_t>(y), width, height };
    context.scissor_dirty = true;
}

void sync_stencil_func(DKContext &context, const bool is_back) {
    context.stencil_dirty = true;
}

void sync_depth_bias(DKContext &context) {
    context.depth_bias_dirty = true;
}

void sync_point_line_width(DKContext &context, const bool is_front) {
    if (is_front)
        context.line_width_dirty = true;
}

// Y points up in the clip space and viewports have no negative height: the viewport swizzle flips it
static void set_viewport(DKContext &context, float x, float y, float width, float height) {
    context.viewport_flip_y = height >= 0.0f;
    if (height < 0.0f) {
        y += height;
        height = -height;
    }
    context.viewport = DkViewport{ x, y, width, height, 0.0f, 1.0f };
    context.viewport_dirty = true;
}

void sync_viewport_flat(DKContext &context) {
    context.viewport_is_flat = true;
    set_viewport(context, 0.0f, 0.0f, static_cast<float>(context.render_target->width), static_cast<float>(context.render_target->height));
}

static void apply_viewport_real(DKContext &context) {
    const float xScale = context.viewport_x_scale;
    const float yScale = context.viewport_y_scale;

    const float w = std::abs(2 * xScale);
    const float h = 2 * yScale;
    const float x = context.viewport_x_offset - std::abs(xScale);
    const float y = context.viewport_y_offset - yScale;

    const float res_multiplier = context.state.res_multiplier * context.surface_downscale;

    // on gxm: x_f = xOffset + xScale * (x / w)
    // the depth viewport is applied directly in the shader
    set_viewport(context, x * res_multiplier, y * res_multiplier, w * res_multiplier, h * res_multiplier);
}

void sync_viewport_real(DKContext &context, const float xOffset, const float yOffset, const float zOffset,
    const float xScale, const float yScale, const float zScale) {
    context.viewport_is_flat = false;
    context.viewport_x_offset = xOffset;
    context.viewport_y_offset = yOffset;
    context.viewport_x_scale = xScale;
    context.viewport_y_scale = yScale;

    apply_viewport_real(context);
}

// Unchanged guest viewport and clip values are not resent when the scene scale changes.
void refresh_viewport_and_clipping(DKContext &context) {
    if (context.viewport_is_flat)
        sync_viewport_flat(context);
    else
        apply_viewport_real(context);
    sync_clipping(context);
    context.line_width_dirty = true;
}

#ifndef __SWITCH2__
// Engine3D::ViewportTransform[0].TranslateX/Y (2 increasing words at method 0x283)
constexpr uint32_t METHOD_VIEWPORT_TRANSLATE_XY = (1U << 29) | (2U << 16) | 0x283U;
#endif

void flush_dynamic_state(DKContext &context, const bool is_line_draw, const float guard_band, const float units_per_pixel) {
    const DkCmdBuf cmd = context.state.cmd;
    const GxmRecordState &record = context.record;
    const float raster_scale = context.state.res_multiplier * context.surface_downscale;

    if (context.viewport_dirty || context.viewport_growth != guard_band) {
        DkViewport viewport = context.viewport;
        viewport.x -= viewport.width * (guard_band - 1.0f) * 0.5f;
        viewport.y -= viewport.height * (guard_band - 1.0f) * 0.5f;
        viewport.width *= guard_band;
        viewport.height *= guard_band;
        context.viewport_growth = guard_band;
        dkCmdBufSetViewports(cmd, 0, &viewport, 1);
        const DkViewportSwizzle swizzle{ DkSwizzle_PositiveX, context.viewport_flip_y ? DkSwizzle_NegativeY : DkSwizzle_PositiveY, DkSwizzle_PositiveZ, DkSwizzle_PositiveW };
        dkCmdBufSetViewportSwizzles(cmd, 0, &swizzle, 1);
        context.viewport_dirty = false;
        context.line_viewport_offset = false;
    }

#ifndef __SWITCH2__
    // SGX543 expands lines with top-left fill ([p - w/2, p + w/2)), so both
    // pixel-center (0.5, W - 0.5) and integer-edge (1, W) lines hit pixels 0 and W - 1.
    // Maxwell uses diamond-exit (floor(p)), which misses border texels on integer-edge
    // lines (e.g. shadow-map border clears). Shifting line draws by -0.25 guest pixels
    // centers both conventions on the same host pixels without changing the clip rect.
    if (context.line_viewport_offset != is_line_draw) {
        const float delta = is_line_draw ? -0.25f * raster_scale : 0.0f;
        const float offset_x = context.viewport.x + 0.5f * context.viewport.width + delta;
        const float offset_y = context.viewport.y + 0.5f * context.viewport.height + delta;
        uint32_t words[3];
        words[0] = METHOD_VIEWPORT_TRANSLATE_XY;
        std::memcpy(&words[1], &offset_x, sizeof(float));
        std::memcpy(&words[2], &offset_y, sizeof(float));
        dkCmdBufReplayCmds(cmd, words, 3);
        context.line_viewport_offset = is_line_draw;
    }
#endif

    // the viewport may reach past the guard band, the scissor ends the draw at its pixels
    DkScissor scissor = context.scissor;
    if (std::array<int32_t, 4> band; get_guard_band_pixels(record, units_per_pixel, raster_scale, band)) {
        const int64_t left = std::max<int64_t>(scissor.x, band[0]);
        const int64_t top = std::max<int64_t>(scissor.y, band[1]);
        const int64_t right = std::max(std::min<int64_t>(int64_t(scissor.x) + scissor.width, band[2]), left);
        const int64_t bottom = std::max(std::min<int64_t>(int64_t(scissor.y) + scissor.height, band[3]), top);
        scissor = { static_cast<uint32_t>(left), static_cast<uint32_t>(top), static_cast<uint32_t>(right - left), static_cast<uint32_t>(bottom - top) };
    }
    if (context.scissor_dirty || memcmp(&scissor, &context.scissor_set, sizeof(scissor)) != 0) {
        dkCmdBufSetScissors(cmd, 0, &scissor, 1);
        context.scissor_set = scissor;
        context.scissor_dirty = false;
    }

    if (context.stencil_dirty) {
        const GxmStencilStateValues &front = record.front_stencil_state_values;
        if (record.two_sided == SCE_GXM_TWO_SIDED_DISABLED) {
            // the back state is not used when two sided is disabled
            dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, front.write_mask, front.ref, front.compare_mask);
        } else {
            const GxmStencilStateValues &back = record.back_stencil_state_values;
            dkCmdBufSetStencil(cmd, DkFace_Front, front.write_mask, front.ref, front.compare_mask);
            dkCmdBufSetStencil(cmd, DkFace_Back, back.write_mask, back.ref, back.compare_mask);
        }
        context.stencil_dirty = false;
    }

    if (context.depth_bias_dirty) {
        // the slope factor applies per pixel, so it scales with the resolution
        dkCmdBufSetDepthBias(cmd, static_cast<float>(record.depth_bias_unit), 0.0f, static_cast<float>(record.depth_bias_slope) * raster_scale);
        context.depth_bias_dirty = false;
    }

    if (context.line_width_dirty) {
        const float extra = (raster_scale >= 2.0f) ? std::floor(0.5f * raster_scale) : 0.0f;
        dkCmdBufSetLineWidth(cmd, record.line_width * raster_scale + extra);
        context.line_width_dirty = false;
    }
}

void sync_visibility_buffer(DKContext &context, Ptr<uint32_t> buffer, uint32_t stride) {
    context.end_visibility_query();
    if (!buffer) {
        context.current_visibility_buffer = nullptr;
        return;
    }

    auto ite = context.visibility_buffers.find(buffer.address());
    if (ite == context.visibility_buffers.end()) {
        VisibilityBuffer visibility{ buffer.address(), static_cast<uint32_t>(stride / sizeof(uint32_t)) };
        visibility.result_scenes.resize(std::max(visibility.size, 1U));
        ite = context.visibility_buffers.emplace(buffer.address(), std::move(visibility)).first;
    }

    context.current_visibility_buffer = &ite->second;
}

void sync_visibility_index(DKContext &context, bool enable, uint32_t index, bool is_increment) {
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

void refresh_pipeline(DKContext &context) {
    context.refresh_pipeline = true;
}

} // namespace renderer::deko3d
