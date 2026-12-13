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
#include <renderer/types.h>
#include <util/log.h>

#include <xxh3.h>

#include <cstring>

namespace renderer::deko3d {

DKContext::DKContext(DKState &state, MemState &mem)
    : state(state)
    , mem(mem) {
    memset(&prev_vert_ublock, 0, sizeof(shader::RenderVertUniformBlock));
    memset(&prev_frag_ublock, 0, sizeof(shader::RenderFragUniformBlock));

    // default values for the viewport and scissors
    viewport = DkViewport{ 0.0f, 0.0f, 960.0f * state.res_multiplier, 544.0f * state.res_multiplier, 0.0f, 1.0f };
    viewport_flip_y = true;
    scissor = DkScissor{ 0, 0, static_cast<uint32_t>(960 * state.res_multiplier), static_cast<uint32_t>(544 * state.res_multiplier) };

    if (!state.gpu_request_wait_thread.joinable())
        state.gpu_request_wait_thread = std::thread(&DKState::wait_thread_function, &state, std::cref(mem));
}

DKContext::~DKContext() {
    std::erase(state.contexts, this);
}

DKRenderTarget::DKRenderTarget(DKState &state, const SceGxmRenderTargetParams &params)
    : state(state) {
    width = static_cast<uint16_t>(params.width * state.res_multiplier);
    height = static_cast<uint16_t>(params.height * state.res_multiplier);
    base_width = width;
    base_height = height;

    uint32_t ds_width = width;
    uint32_t ds_height = height;
    if (params.multisampleMode == SCE_GXM_MULTISAMPLE_4X) {
        // the depth buffer may need to be 4x bigger if we use a texture without downscale
        ds_width *= 2;
        ds_height *= 2;
    }

    // fragment programs can read the color as a texture
    if (state.create_image(color, DkImageFormat_RGBA8_Unorm, width, height, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine))
        color.slot = state.allocate_image_slot(color.view());
    state.create_image(depthstencil, DkImageFormat_Z24S8, ds_width, ds_height, DkImageFlags_UsageRender);

    if (state.features.use_mask_bit) {
        if (state.create_image(mask, DkImageFormat_RGBA8_Unorm, ds_width, ds_height, DkImageFlags_UsageRender))
            mask.slot = state.allocate_image_slot(mask.view());
    }
}

DKRenderTarget::~DKRenderTarget() {
    state.destroy_image(color);
    state.destroy_image(depthstencil);
    state.destroy_image(mask);
}

bool create(DKState &state, std::unique_ptr<Context> &context, MemState &mem) {
    context = std::make_unique<DKContext>(state, mem);
    // unregistered by the destructor
    state.contexts.push_back(static_cast<DKContext *>(context.get()));
    return true;
}

bool create(DKState &state, std::unique_ptr<RenderTarget> &rt, const SceGxmRenderTargetParams &params, const FeatureState &features) {
    auto target = std::make_unique<DKRenderTarget>(state, params);
    const bool created = target->color && target->depthstencil;
    rt = std::move(target);
    return created;
}

void destroy(DKState &state, std::unique_ptr<RenderTarget> &rt) {
    // done by its destructor
}

bool create(std::unique_ptr<VertexProgram> &vp, DKState &state, const SceGxmProgram &program) {
    vp = std::make_unique<VertexProgram>();
    const auto outputs = gxp::get_vertex_outputs(program);
    constexpr SceGxmVertexProgramOutputs locations[] = {
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_POSITION,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_COLOR0,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_COLOR1,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_FOG,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD0,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD1,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD2,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD3,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD4,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD5,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD6,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD7,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD8,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_TEXCOORD9,
        SCE_GXM_VERTEX_PROGRAM_OUTPUT_PSIZE
    };
    vp->varying_location_mask = 0;
    for (uint32_t location = 0; location < std::size(locations); ++location)
        if (outputs & locations[location])
            vp->varying_location_mask |= 1U << location;

    vp->deko3d_buffers = shader::get_deko3d_buffer_layout(program);
    vp->uniform_read_sizes = shader::usse::get_uniform_read_sizes(program);
    vp->buffer_store = (program.program_flags & SCE_GXM_PROGRAM_FLAG_BUFFER_STORE) != 0;

    return true;
}

bool create(std::unique_ptr<FragmentProgram> &fp, DKState &state, const SceGxmProgram &program, const SceGxmBlendInfo *blend) {
    auto fragment = std::make_unique<DKFragmentProgram>();
    fragment->deko3d_buffers = shader::get_deko3d_buffer_layout(program);
    fragment->uniform_read_sizes = shader::usse::get_uniform_read_sizes(program);
    fragment->buffer_store = (program.program_flags & SCE_GXM_PROGRAM_FLAG_BUFFER_STORE) != 0;
    dkBlendStateDefaults(&fragment->blending);
    dkBlendStateSetFactors(&fragment->blending, DkBlendFactor_One, DkBlendFactor_Zero, DkBlendFactor_One, DkBlendFactor_Zero);

    // programs using native color can't use traditional blending
    if (blend != nullptr && !program.is_native_color()) {
        uint32_t color_mask = 0;
        if (blend->colorMask & SCE_GXM_COLOR_MASK_R)
            color_mask |= DkColorMask_R;
        if (blend->colorMask & SCE_GXM_COLOR_MASK_G)
            color_mask |= DkColorMask_G;
        if (blend->colorMask & SCE_GXM_COLOR_MASK_B)
            color_mask |= DkColorMask_B;
        if (blend->colorMask & SCE_GXM_COLOR_MASK_A)
            color_mask |= DkColorMask_A;
        fragment->color_mask = color_mask;

        // Blending applies to both channels; NONE requires pass-through factors.
        const bool color_is_blended = blend->colorFunc != SCE_GXM_BLEND_FUNC_NONE;
        const bool alpha_is_blended = blend->alphaFunc != SCE_GXM_BLEND_FUNC_NONE;

        fragment->blend_enable = color_is_blended || alpha_is_blended;
        dkBlendStateSetOps(&fragment->blending, translate_blend_func(blend->colorFunc), translate_blend_func(blend->alphaFunc));
        dkBlendStateSetFactors(&fragment->blending,
            color_is_blended ? translate_blend_factor(blend->colorSrc) : DkBlendFactor_One,
            color_is_blended ? translate_blend_factor(blend->colorDst) : DkBlendFactor_Zero,
            alpha_is_blended ? translate_blend_factor(blend->alphaSrc) : DkBlendFactor_One,
            alpha_is_blended ? translate_blend_factor(blend->alphaDst) : DkBlendFactor_Zero);
    }

    // part of the pipeline key
    const uint32_t hashed[] = {
        static_cast<uint32_t>(fragment->blend_enable), fragment->color_mask,
        static_cast<uint32_t>(fragment->blending.colorBlendOp), static_cast<uint32_t>(fragment->blending.srcColorBlendFactor),
        static_cast<uint32_t>(fragment->blending.dstColorBlendFactor), static_cast<uint32_t>(fragment->blending.alphaBlendOp),
        static_cast<uint32_t>(fragment->blending.srcAlphaBlendFactor), static_cast<uint32_t>(fragment->blending.dstAlphaBlendFactor)
    };
    fragment->blending_hash = XXH_INLINE_XXH3_64bits(hashed, sizeof(hashed));

    fp = std::move(fragment);
    return true;
}

} // namespace renderer::deko3d
