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

#include <gxm/types.h>
#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/state.h>
#include <renderer/vulkan/functions.h>
#include <renderer/vulkan/state.h>
#ifdef __SWITCH__
#include <renderer/deko3d/functions.h>
#include <renderer/deko3d/state.h>
#include <renderer/lsfg_config.h>
#endif

#include <config/state.h>
#include <gxm/functions.h>
#include <renderer/functions.h>
#include <util/align.h>
#include <util/log.h>
#include <util/tracy.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace renderer {

static void layout_ssbo_offset_from_uniform_buffer_sizes(UniformBufferSizes &sizes, UniformBufferSizes &offsets, std::size_t &total_hold) {
    std::uint32_t last_offset = 0;

    for (std::size_t i = 0; i < sizes.size(); i++) {
        if (sizes[i] != 0) {
            // Round to vec4 unit
            offsets[i] = last_offset;
            last_offset += align(sizes[i], 4);
        } else {
            offsets[i] = static_cast<std::uint32_t>(-1);
        }
    }

    total_hold = static_cast<std::size_t>(last_offset);
}

COMMAND(handle_create_context) {
    TRACY_FUNC_COMMANDS(handle_create_context);
    std::unique_ptr<Context> *ctx = helper.pop<std::unique_ptr<Context> *>();
    bool result = false;

    switch (renderer.current_backend) {
    case Backend::OpenGL: {
        result = gl::create(*ctx);
        break;
    }

    case Backend::Vulkan: {
        result = vulkan::create(dynamic_cast<vulkan::VKState &>(renderer), *ctx, mem);
        break;
    }

#ifdef __SWITCH__
    case Backend::Deko3D: {
        result = deko3d::create(dynamic_cast<deko3d::DKState &>(renderer), *ctx, mem);
        break;
    }
#endif

    default: {
        REPORT_MISSING(renderer.current_backend);
        break;
    }
    }

    renderer.context = ctx->get();

    // fill with default values
    renderer.context->shader_hints = {
        .attributes = nullptr,
        .color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR
    };
    std::fill_n(renderer.context->shader_hints.vertex_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    std::fill_n(renderer.context->shader_hints.fragment_textures, SCE_GXM_MAX_TEXTURE_UNITS, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);

    complete_command(renderer, helper, result);
}

COMMAND(handle_destroy_context) {
    TRACY_FUNC_COMMANDS(handle_destroy_context);
    std::unique_ptr<Context> *ctx = helper.pop<std::unique_ptr<Context> *>();

    if (renderer.context == ctx->get())
        renderer.context = nullptr;
    if (renderer.current_backend == Backend::OpenGL) {
        auto &gl_state = dynamic_cast<gl::GLState &>(renderer);
        if (gl_state.last_scene_context == ctx->get())
            gl_state.last_scene_context = nullptr;
    }
    ctx->reset();

    complete_command(renderer, helper, 0);
}

COMMAND(handle_create_render_target) {
    TRACY_FUNC_COMMANDS(handle_create_render_target);
    std::unique_ptr<RenderTarget> *render_target = helper.pop<std::unique_ptr<RenderTarget> *>();
    SceGxmRenderTargetParams *params = helper.pop<SceGxmRenderTargetParams *>();

    bool result = false;

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        result = gl::create(dynamic_cast<gl::GLState &>(renderer), *render_target, *params, features);
        break;

    case Backend::Vulkan:
        result = vulkan::create(dynamic_cast<vulkan::VKState &>(renderer), *render_target, *params, features);
        break;

#ifdef __SWITCH__
    case Backend::Deko3D:
        result = deko3d::create(dynamic_cast<deko3d::DKState &>(renderer), *render_target, *params, features);
        break;
#endif

    default:
        REPORT_MISSING(renderer.current_backend);
        break;
    }
    (*render_target)->multisample_mode = params->multisampleMode;
    (*render_target)->guest_width = params->width;
    (*render_target)->guest_height = params->height;
    (*render_target)->has_macroblock_sync = (params->flags & SCE_GXM_RENDER_TARGET_MACROTILE_SYNC);
    if ((*render_target)->has_macroblock_sync) {
        // there are between 1 and 4 macroblocks in the x and y direction
        uint16_t nb_macroblocks_x = (params->flags >> 8) & 0b111;
        uint16_t nb_macroblocks_y = (params->flags >> 12) & 0b111;

        // the width and height should be multiple of 128
        (*render_target)->macroblock_width = static_cast<uint16_t>((params->width / nb_macroblocks_x) * renderer.res_multiplier);
        (*render_target)->macroblock_height = static_cast<uint16_t>((params->height / nb_macroblocks_y) * renderer.res_multiplier);
    }

    complete_command(renderer, helper, result);
}

COMMAND(handle_destroy_render_target) {
    TRACY_FUNC_COMMANDS(handle_destroy_render_target);
    std::unique_ptr<RenderTarget> *render_target = helper.pop<std::unique_ptr<RenderTarget> *>();

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        break;

    case Backend::Vulkan:
        vulkan::destroy(dynamic_cast<vulkan::VKState &>(renderer), *render_target);
        break;

#ifdef __SWITCH__
    case Backend::Deko3D:
        deko3d::destroy(dynamic_cast<deko3d::DKState &>(renderer), *render_target);
        break;
#endif

    default:
        REPORT_MISSING(renderer.current_backend);
        break;
    }

    render_target->reset();

    complete_command(renderer, helper, 0);
}

COMMAND(handle_memory_map) {
    TRACY_FUNC_COMMANDS(handle_memory_map);
    const Ptr<void> addr = helper.pop<Ptr<void>>();
    const uint32_t size = helper.pop<uint32_t>();

    if (renderer.current_backend != Backend::OpenGL)
        renderer.map_memory(mem, addr, size);

    complete_command(renderer, helper, 0);
}

COMMAND(handle_memory_unmap) {
    TRACY_FUNC_COMMANDS(handle_memory_unmap);

    const Ptr<void> addr = helper.pop<Ptr<void>>();

    // the queued work may use the mapping
    renderer.completions.finish();
    if (renderer.current_backend != Backend::OpenGL)
        renderer.unmap_memory(mem, addr);

    complete_command(renderer, helper, 0);
}

// Client
bool create(std::unique_ptr<FragmentProgram> &fp, State &state, const SceGxmProgram &program, const SceGxmBlendInfo *blend, GXPPtrMap &gxp_ptr_map, const SceGxmOutputRegisterFormat output_format) {
    switch (state.current_backend) {
    case Backend::OpenGL:
        gl::create(fp, dynamic_cast<gl::GLState &>(state), program, blend);
        break;

    case Backend::Vulkan:
        vulkan::create(fp, dynamic_cast<vulkan::VKState &>(state), program, blend);
        break;

#ifdef __SWITCH__
    case Backend::Deko3D:
        deko3d::create(fp, dynamic_cast<deko3d::DKState &>(state), program, blend);
        break;
#endif

    default:
        REPORT_MISSING(state.current_backend);
        return false;
    }

    // Try to hash this shader
    fp->hash = sha256(&program, program.size);
    fp->output_register_format = output_format;
    if (program.is_native_color()) {
        // Native color translations depend on the requested register format.
        std::array<uint8_t, sizeof(Sha256Hash) + 1> keyed;
        std::copy(fp->hash.begin(), fp->hash.end(), keyed.begin());
        keyed.back() = static_cast<uint8_t>(output_format);
        fp->hash = sha256(keyed.data(), keyed.size());
    }
    gxp_ptr_map.emplace(fp->hash, &program);

    fp->buffer_count = shader::usse::get_uniform_buffer_sizes(program, fp->uniform_buffer_sizes);
    layout_ssbo_offset_from_uniform_buffer_sizes(fp->uniform_buffer_sizes, fp->uniform_buffer_data_offsets, fp->max_total_uniform_buffer_storage);
    fp->textures_used = gxp::get_textures_used(program);
    fp->texture_count = std::bit_width(fp->textures_used.to_ulong());

    return true;
}

float get_host_guard_band(const GxmRecordState &record, float units_per_pixel, float scale, float screen_width, float screen_height, const HostViewportLimits &limits) {
    if (record.viewport_flat)
        return 1.0f;

    float guard_band = HOST_GUARD_BAND;
    const float smaller = std::min(std::abs(record.viewport_xy[2]), std::abs(record.viewport_xy[3])) / units_per_pixel;
    const bool measured = screen_width / units_per_pixel == 960.0f && screen_height / units_per_pixel == 544.0f;
    // a viewport of less than a pixel would be many times larger
    if (measured && smaller >= 1.0f)
        guard_band += 1.0f / smaller;

    for (int axis = 0; axis < 2; axis++) {
        const float half = std::abs(record.viewport_xy[2 + axis]) * scale;
        const float center = record.viewport_xy[axis] * scale;
        // from the center to the closest limit
        const float room = std::min({ limits.max_size[axis] / 2.0f, limits.bounds[1] - center, center - limits.bounds[0] });
        if (half * guard_band > room)
            guard_band = std::max(room / half, 1.0f);
    }
    return guard_band;
}

bool get_guard_band_pixels(const GxmRecordState &record, float units_per_pixel, float scale, std::array<int32_t, 4> &pixels) {
    if (record.viewport_flat)
        return false;
    for (int axis = 0; axis < 2; axis++) {
        const float half = std::abs(record.viewport_xy[2 + axis]) * HOST_GUARD_BAND;
        for (int end = 0; end < 2; end++) {
            const float edge = record.viewport_xy[axis] + (end ? half : -half);
            const float snapped = std::floor(edge / units_per_pixel * 16.0f + 0.5f) / 16.0f * units_per_pixel;
            const float first = std::ceil(snapped * scale - 0.5f);
            if (std::isnan(first))
                return false;
            pixels[axis + 2 * end] = static_cast<int32_t>(std::clamp(first, -1048576.0f, 1048576.0f));
        }
    }
    return true;
}

bool create(std::unique_ptr<VertexProgram> &vp, State &state, const SceGxmProgram &program, GXPPtrMap &gxp_ptr_map, const std::vector<SceGxmVertexAttribute> &attributes) {
    switch (state.current_backend) {
    case Backend::OpenGL:
        gl::create(vp, dynamic_cast<gl::GLState &>(state), program);
        break;

    case Backend::Vulkan:
        vulkan::create(vp, dynamic_cast<vulkan::VKState &>(state), program);
        break;

#ifdef __SWITCH__
    case Backend::Deko3D:
        deko3d::create(vp, dynamic_cast<deko3d::DKState &>(state), program);
        break;
#endif

    default:
        REPORT_MISSING(state.current_backend);
        return false;
    }

    // Hash this shader
    vp->hash = sha256(&program, program.size);
    gxp_ptr_map.emplace(vp->hash, &program);

    vp->buffer_count = shader::usse::get_uniform_buffer_sizes(program, vp->uniform_buffer_sizes);
    shader::usse::get_attribute_informations(program, vp->attribute_infos);
    layout_ssbo_offset_from_uniform_buffer_sizes(vp->uniform_buffer_sizes, vp->uniform_buffer_data_offsets, vp->max_total_uniform_buffer_storage);
    vp->textures_used = gxp::get_textures_used(program);
    vp->texture_count = std::bit_width(vp->textures_used.to_ulong());

    if (vp->attribute_infos.empty()) {
        // Insert some symbols here
        if (program.primary_reg_count != 0) {
            for (size_t i = 0; i < attributes.size(); i++) {
                vp->attribute_infos.emplace(attributes[i].regIndex, shader::usse::AttributeInformation(static_cast<uint16_t>(i), SCE_GXM_PARAMETER_TYPE_F32, 1, false, false, false));
            }
        }
    }

    return true;
}

void create(SceGxmSyncObject *sync, State &state) {
    // Set as if the last display was already done
    sync->last_display = 0;
    sync->timestamp_current = 0;
    sync->timestamp_ahead = 0;
    sync->being_deleted = false;
}

void destroy(SceGxmSyncObject *sync, State &state, const std::function<void()> &dealloc) {
    // Queued signals may still reference the sync object.
    if (state.completions.has_signal(sync))
        state.completions.push(HostWork{ dealloc });
    else
        dealloc();
}

bool init(FrameHost &frame, std::unique_ptr<State> &state, Backend backend, const Config &config, const Root &root_paths) {
#ifdef __SWITCH__
    lsfg_config::set_from_config(config.current_config);
#endif
    switch (backend) {
    case Backend::OpenGL:
        state = std::make_unique<gl::GLState>();
        state->frame = &frame;
        state->init_paths(root_paths);
        state->sys_lang = config.current_config.sys_lang;
        if (!gl::create(state, config))
            return false;
        break;

    case Backend::Vulkan:
        state = std::make_unique<vulkan::VKState>(config.current_config.gpu_idx);
        state->frame = &frame;
        state->init_paths(root_paths);
        state->sys_lang = config.current_config.sys_lang;
        if (!vulkan::create(state, config))
            return false;
        break;

#ifdef __SWITCH__
    case Backend::Deko3D:
        state = std::make_unique<deko3d::DKState>();
        state->frame = &frame;
        state->init_paths(root_paths);
        state->sys_lang = config.current_config.sys_lang;
        if (!deko3d::create(state, config))
            return false;
        break;
#endif

    default:
        LOG_ERROR("Cannot create a renderer with unsupported backend {}.", static_cast<int>(backend));
        return false;
    }

    state->current_backend = backend;

    // Can change this
#ifdef VITA3K_SWITCH32
    // How far the game may run ahead of the render thread, in command lists
    // (roughly one per scene). A 3D game submits about 11 a frame, so 30 let it
    // queue nearly 3 frames, all of it input lag; 16 still lets the game's CPU
    // work overlap the render thread's. switch-low-latency halves that: about
    // two thirds of a frame less lag, less slack in the heaviest scenes. A game
    // with more scenes a frame gets more room (submit_command_list).
    state->min_pending_lists = config.switch_low_latency ? 8 : 16;
    state->command_buffer_queue.maxPendingCount_ = state->min_pending_lists;
#else
    state->command_buffer_queue.maxPendingCount_ = 30;
#endif

    return true;
}
} // namespace renderer
