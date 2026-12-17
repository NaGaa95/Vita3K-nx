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

#include <renderer/deko3d/screen_renderer.h>

#include <renderer/deko3d/state.h>

#include <dialog/state.h>
#include <display/state.h>
#include <mem/functions.h>
#include <overlay/display_manager.h>
#include <util/align.h>
#include <util/fs.h>
#include <util/log.h>

#include <switch.h>
#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace renderer::deko3d {

constexpr uint32_t SCREEN_PARAMS_BINDING = 0;
struct ScreenParams {
    // left, top, right and bottom of the shown part
    float uvs[4];
    float inv_frame_size[2];
    float padding[2];
};

static const char *const screen_vertex_source = R"(#version 460

layout(std140, binding = 0) uniform ScreenParams {
    vec4 uvs;
    vec2 inv_frame_size;
} pc;

layout(location = 0) out vec2 uv_frag;

void main() {
    bool right = (gl_VertexID & 1) == 0;
    bool bottom = (gl_VertexID & 2) != 0;
    gl_Position = vec4(right ? 1.0 : -1.0, bottom ? 1.0 : -1.0, 0.0, 1.0);
    uv_frag = vec2(right ? pc.uvs.z : pc.uvs.x, bottom ? pc.uvs.w : pc.uvs.y);
}
)";

static const char *const screen_fragment_source = R"(#version 460

layout(location = 0) in vec2 uv_frag;
layout(binding = 0) uniform sampler2D fb;

layout(location = 0) out vec4 color_frag;

void main() {
    color_frag = vec4(texture(fb, uv_frag).rgb, 1.0);
}
)";

// For a frame much larger than the screen: four reads for each pixel, as one misses most of the frame
static const char *const screen_reduce_source = R"(#version 460

layout(location = 0) in vec2 uv_frag;
layout(binding = 0) uniform sampler2D fb;

layout(location = 0) out vec4 color_frag;

void main() {
    vec4 offset = 0.25 * vec4(dFdx(uv_frag.x), dFdy(uv_frag.y), -dFdx(uv_frag.x), -dFdy(uv_frag.y));
    vec3 color = texture(fb, uv_frag + offset.xy).rgb + texture(fb, uv_frag + offset.zy).rgb
        + texture(fb, uv_frag + offset.xw).rgb + texture(fb, uv_frag + offset.zw).rgb;
    color_frag = vec4(0.25 * color, 1.0);
}
)";

static const char *const screen_bicubic_source = R"(#version 460

layout(location = 0) in vec2 uv_frag;
layout(binding = 0) uniform sampler2D fb;

layout(location = 0) out vec4 color_frag;

vec4 cubic(float v) {
    vec4 n = vec4(1.0, 2.0, 3.0, 4.0) - v;
    vec4 s = n * n * n;
    float x = s.x;
    float y = s.y - 4.0 * s.x;
    float z = s.z - 4.0 * s.y + 6.0 * s.x;
    float w = 6.0 - x - y - z;
    return vec4(x, y, z, w) * (1.0 / 6.0);
}

vec4 textureBicubic(sampler2D tex_sampler, vec2 texCoords) {
    vec2 texSize = vec2(textureSize(tex_sampler, 0));
    vec2 invTexSize = 1.0 / texSize;

    texCoords = texCoords * texSize - 0.5;

    vec2 fxy = fract(texCoords);
    texCoords -= fxy;

    vec4 xcubic = cubic(fxy.x);
    vec4 ycubic = cubic(fxy.y);

    vec4 c = texCoords.xxyy + vec2(-0.5, +1.5).xyxy;

    vec4 s = vec4(xcubic.xz + xcubic.yw, ycubic.xz + ycubic.yw);
    vec4 offset = c + vec4(xcubic.yw, ycubic.yw) / s;

    offset *= invTexSize.xxyy;

    vec4 sample0 = texture(tex_sampler, offset.xz);
    vec4 sample1 = texture(tex_sampler, offset.yz);
    vec4 sample2 = texture(tex_sampler, offset.xw);
    vec4 sample3 = texture(tex_sampler, offset.yw);

    float sx = s.x / (s.x + s.y);
    float sy = s.z / (s.z + s.w);

    return mix(mix(sample3, sample2, sx), mix(sample1, sample0, sx), sy);
}

void main() {
    color_frag = vec4(textureBicubic(fb, uv_frag).rgb, 1.0);
}
)";

static const char *const screen_fxaa_source = R"(#version 460

layout(location = 0) in vec2 uv_frag;
layout(binding = 0) uniform sampler2D fb;

layout(std140, binding = 0) uniform ScreenParams {
    vec4 uvs;
    vec2 inv_frame_size;
} pc;

layout(location = 0) out vec4 color_frag;

void main() {
    float FXAA_SPAN_MAX = 8.0;
    float FXAA_REDUCE_MUL = 1.0 / 8.0;
    float FXAA_REDUCE_MIN = 1.0 / 128.0;

    vec3 rgbNW = texture(fb, uv_frag + (vec2(-1.0, -1.0) * pc.inv_frame_size)).xyz;
    vec3 rgbNE = texture(fb, uv_frag + (vec2(1.0, -1.0) * pc.inv_frame_size)).xyz;
    vec3 rgbSW = texture(fb, uv_frag + (vec2(-1.0, 1.0) * pc.inv_frame_size)).xyz;
    vec3 rgbSE = texture(fb, uv_frag + (vec2(1.0, 1.0) * pc.inv_frame_size)).xyz;
    vec3 rgbM = texture(fb, uv_frag).xyz;

    vec3 luma = vec3(0.299, 0.587, 0.114);
    float lumaNW = dot(rgbNW, luma);
    float lumaNE = dot(rgbNE, luma);
    float lumaSW = dot(rgbSW, luma);
    float lumaSE = dot(rgbSE, luma);
    float lumaM = dot(rgbM, luma);

    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));

    vec2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y = ((lumaNW + lumaSW) - (lumaNE + lumaSE));

    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * FXAA_REDUCE_MUL), FXAA_REDUCE_MIN);

    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);

    dir = min(vec2(FXAA_SPAN_MAX, FXAA_SPAN_MAX), max(vec2(-FXAA_SPAN_MAX, -FXAA_SPAN_MAX), dir * rcpDirMin)) * pc.inv_frame_size;

    vec3 rgbA = (1.0 / 2.0) * (texture(fb, uv_frag.xy + dir * (1.0 / 3.0 - 0.5)).xyz + texture(fb, uv_frag.xy + dir * (2.0 / 3.0 - 0.5)).xyz);
    vec3 rgbB = rgbA * (1.0 / 2.0) + (1.0 / 4.0) * (texture(fb, uv_frag.xy + dir * (0.0 / 3.0 - 0.5)).xyz + texture(fb, uv_frag.xy + dir * (3.0 / 3.0 - 0.5)).xyz);
    float lumaB = dot(rgbB, luma);

    if ((lumaB < lumaMin) || (lumaB > lumaMax))
        color_frag = vec4(rgbA, 1.0);
    else
        color_frag = vec4(rgbB, 1.0);
}
)";

struct FsrParams {
    float constants[4][4];
    // of the upscaled image on the screen
    float origin[2];
    float padding[2];
};

// For the FidelityFX headers, which only use packHalf2x16 for a constant that is never read
static const char *const fsr_header = R"(#version 460
#define A_GPU 1
#define A_GLSL 1
#define packHalf2x16(v) 0u
)";

static const char *const fsr_interface = R"(
layout(location = 0) in vec2 uv_frag;
layout(binding = 0) uniform sampler2D fb;

layout(std140, binding = 0) uniform FsrParams {
    uvec4 constants[4];
    vec2 origin;
} pc;

layout(location = 0) out vec4 color_frag;
)";

static const char *const fsr_easu_source = R"(
AF4 FsrEasuRF(AF2 p) { return textureGather(fb, p, 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(fb, p, 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(fb, p, 2); }

void main() {
    AF3 c;
    FsrEasuF(c, AU2(gl_FragCoord.xy), pc.constants[0], pc.constants[1], pc.constants[2], pc.constants[3]);
    color_frag = vec4(c, 1.0);
}
)";

static const char *const fsr_rcas_source = R"(
AF4 FsrRcasLoadF(ASU2 p) { return texelFetch(fb, clamp(p, ivec2(0), textureSize(fb, 0) - 1), 0); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}

void main() {
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, AU2(gl_FragCoord.xy - pc.origin), pc.constants[0]);
    color_frag = vec4(c, 1.0);
}
)";

// Reads the frame itself at the pixels of the screen. The position given to FsrRcasF is the distance to this pixel
static const char *const fsr_sharpen_source = R"(
AF4 FsrRcasLoadF(ASU2 p) {
    vec4 limits = AF4_AU4(pc.constants[1]);
    return texture(fb, clamp(uv_frag + vec2(p) * AF2_AU2(pc.constants[2].xy), limits.xy, limits.zw));
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}

void main() {
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, AU2(0), pc.constants[0]);
    color_frag = vec4(c, 1.0);
}
)";

// Above 2x on a 720p screen, and above 3x on a 1080p one
static bool is_much_larger(const Viewport &viewport, float width, float height) {
    return viewport.width > 1.6f * width || viewport.height > 1.6f * height;
}

ScreenRenderer::ScreenRenderer(DKState &state)
    : state(state)
    , frame_generation(state)
    , mako_post(state) {}

void ScreenRenderer::load_fsr_shaders() {
    const fs::path folder = state.static_assets / "shaders-builtin";
    std::vector<char> ffx_a;
    std::vector<char> ffx_fsr1;
    if (!fs_utils::read_data(folder / "ffx_a.h", ffx_a) || !fs_utils::read_data(folder / "ffx_fsr1.h", ffx_fsr1)) {
        LOG_ERROR("Could not open the FidelityFX headers, FSR is not available");
        return;
    }

    const std::string library = std::string(ffx_a.data(), ffx_a.size()) + std::string(ffx_fsr1.data(), ffx_fsr1.size()) + fsr_interface;
    if (!state.shader_cache.load_builtin(fsr_easu_shader, "fsr_easu.frag", std::string(fsr_header) + "#define FSR_EASU_F 1\n" + library + fsr_easu_source, DkStage_Fragment)
        || !state.shader_cache.load_builtin(fsr_rcas_shader, "fsr_rcas.frag", std::string(fsr_header) + "#define FSR_RCAS_F 1\n" + library + fsr_rcas_source, DkStage_Fragment)
        || !state.shader_cache.load_builtin(fsr_sharpen_shader, "fsr_sharpen.frag", std::string(fsr_header) + "#define FSR_RCAS_F 1\n" + library + fsr_sharpen_source, DkStage_Fragment))
        LOG_ERROR("The FSR shaders could not be compiled, FSR is not available");
}

bool ScreenRenderer::load_shaders() {
    ShaderCache &cache = state.shader_cache;
    shaders_loaded = cache.load_builtin(vertex_shader, "screen.vert", screen_vertex_source, DkStage_Vertex)
        && cache.load_builtin(fragment_shaders[0], "screen.frag", screen_fragment_source, DkStage_Fragment);
    if (!shaders_loaded)
        return false;

    // optional filters
    cache.load_builtin(fragment_shaders[1], "screen_bicubic.frag", screen_bicubic_source, DkStage_Fragment);
    cache.load_builtin(fragment_shaders[2], "screen_fxaa.frag", screen_fxaa_source, DkStage_Fragment);
    cache.load_builtin(fragment_shaders[3], "screen_reduce.frag", screen_reduce_source, DkStage_Fragment);
    load_fsr_shaders();
    return true;
}

bool ScreenRenderer::create_swapchain() {
    FrameHost *const frame_host = state.frame;
    if (!frame_host)
        return false;

    const int drawable_width = frame_host->drawable_width();
    const int drawable_height = frame_host->drawable_height();
    if (drawable_width <= 0 || drawable_height <= 0)
        return false;

    const DisplayHandle handle = frame_host->handle();
    const auto *const switch_handle = std::get_if<SwitchDisplayHandle>(&handle);
    void *window = switch_handle ? switch_handle->nwindow : nullptr;
    if (!window)
        window = nwindowGetDefault();

    uint32_t flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent;
    uint32_t image_count = 2;
    if (lsfg::is_session_prepared()) {
        // two frames are shown for each one of the game: with a third image, the render thread does not wait in between
        flags |= DkImageFlags_Usage2DEngine;
        image_count = MAX_IMAGE_COUNT;
    } else {
#ifndef __SWITCH2__
        flags |= DkImageFlags_HwCompression;
#endif
    }
    std::array<const DkImage *, MAX_IMAGE_COUNT> handles;
    for (uint32_t i = 0; i < image_count; i++) {
        if (!state.create_image(images[i], DkImageFormat_RGBA8_Unorm, drawable_width, drawable_height, flags)) {
            destroy_swapchain();
            return false;
        }
        handles[i] = &images[i].handle;
    }

    DkSwapchainMaker maker;
    dkSwapchainMakerDefaults(&maker, state.device, window, handles.data(), image_count);
    swapchain = dkSwapchainCreate(&maker);
    if (!swapchain) {
        LOG_ERROR("Could not create the swapchain");
        destroy_swapchain();
        return false;
    }

    width = drawable_width;
    height = drawable_height;
    image_index = -1;
    target = nullptr;
    applied_swap_interval = swap_interval;
#ifdef __SWITCH2__
    nx2DisplayReapply();
    nx2DisplayApply(swap_interval);
#else
    dkSwapchainSetSwapInterval(swapchain, swap_interval);
#endif
    LOG_INFO("Swapchain of {}x{}", width, height);
    return true;
}

void ScreenRenderer::destroy_swapchain() {
    if (state.queue)
        state.wait_idle();
    frame_generation.destroy();

    if (swapchain)
        dkSwapchainDestroy(swapchain);
    swapchain = nullptr;
    image_index = -1;
    target = nullptr;
    for (Image &image : images) {
        if (image)
            state.image_heap.free(image.memory);
        image = {};
    }
    width = 0;
    height = 0;
}

bool ScreenRenderer::create() {
    if (!load_shaders()) {
        LOG_ERROR("The shaders that show the frame could not be compiled");
        return false;
    }
    // the first frame makes it when there is no window yet
    create_swapchain();
    frame_generation.prewarm();
    return true;
}

void ScreenRenderer::cleanup() {
    frame_generation.cleanup();
    destroy_swapchain();
    mako_post.cleanup();
    if (fsr_image)
        state.image_heap.free(fsr_image.memory);
    fsr_image = {};
    if (vita_surface)
        state.image_heap.free(vita_surface.memory);
    vita_surface = {};
}

int ScreenRenderer::acquire_image() {
    if (!state.queue_usable())
        return -1;

    // submit first, so that the GPU works while this waits for the screen
    state.submit();
    if (!state.queue_usable())
        return -1;
    const int index = dkQueueAcquireImage(state.queue, swapchain);
    return index >= 0 && index < static_cast<int>(MAX_IMAGE_COUNT) ? index : -1;
}

bool ScreenRenderer::acquire_target() {
    if (target)
        return true;

    FrameHost *const frame_host = state.frame;
    const int drawable_width = frame_host ? frame_host->drawable_width() : 0;
    const int drawable_height = frame_host ? frame_host->drawable_height() : 0;
    if (drawable_width <= 0 || drawable_height <= 0)
        return false;

    // the size changes when the console is docked
    if (swapchain && (width != static_cast<uint32_t>(drawable_width) || height != static_cast<uint32_t>(drawable_height)))
        destroy_swapchain();
    if (!swapchain && !create_swapchain())
        return false;

    if (lsfg::is_session_prepared() && state.queue_usable())
        target = frame_generation.begin_frame(width, height);
    if (target)
        return true;

    image_index = acquire_image();
    if (image_index >= 0)
        target = &images[image_index];
    return target != nullptr;
}

void ScreenRenderer::begin_frame() {
    const DkCmdBuf cmd = state.cmd;
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);

    const DkImageView view = target->view();
    dkCmdBufBindRenderTarget(cmd, &view, nullptr);
    const DkScissor whole{ 0, 0, width, height };
    dkCmdBufSetScissors(cmd, 0, &whole, 1);
    state.draw_barrier();
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
    state.queue_state_generation++;
}

DisplayRect ScreenRenderer::frame_rect() const {
    return state.display_rect(frame_aspect, width, height);
}

void ScreenRenderer::draw(const Shader &fragment_shader, uint32_t slot, uint32_t sampler_slot, const Viewport &viewport, const Area &area,
    uint32_t target_width, uint32_t target_height, const void *fragment_params, uint32_t fragment_params_size) {
    const DkCmdBuf cmd = state.cmd;

    DkGpuAddr params_address;
    state.hold_draw_data();
    constexpr uint32_t params_size = align(static_cast<uint32_t>(sizeof(ScreenParams)), static_cast<uint32_t>(DK_UNIFORM_BUF_ALIGNMENT));
    const uint32_t own_params_size = align(fragment_params_size, static_cast<uint32_t>(DK_UNIFORM_BUF_ALIGNMENT));
    uint8_t *const params_memory = state.rings[RING_UNIFORM].allocate(params_size + own_params_size, params_address);
    if (!params_memory) {
        state.release_draw_data();
        return;
    }
    const ScreenParams params{
        { viewport.offset_x / static_cast<float>(viewport.texture_width),
            viewport.offset_y / static_cast<float>(viewport.texture_height),
            (viewport.offset_x + viewport.width) / static_cast<float>(viewport.texture_width),
            (viewport.offset_y + viewport.height) / static_cast<float>(viewport.texture_height) },
        { 1.0f / static_cast<float>(viewport.texture_width), 1.0f / static_cast<float>(viewport.texture_height) },
        {}
    };
    memcpy(params_memory, &params, sizeof(params));
    if (fragment_params)
        memcpy(params_memory + params_size, fragment_params, fragment_params_size);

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

    const DkViewport dk_viewport{ area.x, area.y, area.width, area.height, 0.0f, 1.0f };
    dkCmdBufSetViewports(cmd, 0, &dk_viewport, 1);
    const DkViewportSwizzle swizzle{ DkSwizzle_PositiveX, DkSwizzle_NegativeY, DkSwizzle_PositiveZ, DkSwizzle_PositiveW };
    dkCmdBufSetViewportSwizzles(cmd, 0, &swizzle, 1);
    const DkScissor whole{ 0, 0, target_width, target_height };
    dkCmdBufSetScissors(cmd, 0, &whole, 1);

    const DkShader *const shaders[2] = { &vertex_shader.handle, &fragment_shader.handle };
    dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, 2);
    const uint32_t clip_words[2] = { METHOD_USER_CLIP_ENABLE, 0 };
    dkCmdBufReplayCmds(cmd, clip_words, 2);

    dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, SCREEN_PARAMS_BINDING, params_address, params_size);
    if (fragment_params)
        dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, SCREEN_PARAMS_BINDING, params_address + params_size, own_params_size);
    else
        dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, SCREEN_PARAMS_BINDING, params_address, params_size);
    const DkResHandle texture = dkMakeTextureHandle(slot, sampler_slot);
    dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, &texture, 1);

    state.draw_barrier();
    dkCmdBufDraw(cmd, DkPrimitive_TriangleStrip, 4, 1, 0, 0);

    state.release_draw_data();
    state.queue_state_generation++;
}

bool ScreenRenderer::render_fsr(uint32_t slot, const Viewport &viewport) {
    for (const Shader *shader : { &fsr_easu_shader, &fsr_rcas_shader, &fsr_sharpen_shader, &fragment_shaders[3] }) {
        if (shader->status.load(std::memory_order_acquire) != ShaderStatus::Ready)
            return false;
    }

    // whole pixels, as the second pass reads the first one texel by texel
    const DisplayRect rect = frame_rect();
    const uint32_t output_width = std::clamp(static_cast<uint32_t>(std::lround(rect.w)), 1U, width);
    const uint32_t output_height = std::clamp(static_cast<uint32_t>(std::lround(rect.h)), 1U, height);
    const float origin_x = static_cast<float>((width - output_width) / 2);
    const float origin_y = static_cast<float>((height - output_height) / 2);
    const Area output_area{ origin_x, origin_y, static_cast<float>(output_width), static_cast<float>(output_height) };
    const float scale_x = static_cast<float>(viewport.width) / static_cast<float>(output_width);
    const float scale_y = static_cast<float>(viewport.height) / static_cast<float>(output_height);
    const float texel_x = 1.0f / static_cast<float>(viewport.texture_width);
    const float texel_y = 1.0f / static_cast<float>(viewport.texture_height);
    // FsrRcasCon
    const float sharpness = std::exp2(-state.fsr_sharpness.load(std::memory_order_relaxed));

    // there is nothing to upscale in a frame at least as large as the screen
    const bool reduce = is_much_larger(viewport, output_area.width, output_area.height);
    if (!reduce && viewport.width >= output_width && viewport.height >= output_height) {
        const float step_x = scale_x * texel_x;
        const float step_y = scale_y * texel_y;
        const FsrParams params{
            { { sharpness },
                { static_cast<float>(viewport.offset_x) * texel_x + 0.5f * step_x, static_cast<float>(viewport.offset_y) * texel_y + 0.5f * step_y,
                    static_cast<float>(viewport.offset_x + viewport.width) * texel_x - 0.5f * step_x, static_cast<float>(viewport.offset_y + viewport.height) * texel_y - 0.5f * step_y },
                { step_x, step_y } },
            {}, {}
        };
        draw(fsr_sharpen_shader, slot, LINEAR_SAMPLER_SLOT, viewport, output_area, width, height, &params, sizeof(params));
        return true;
    }

    if (!fsr_image || fsr_image.width != output_width || fsr_image.height != output_height) {
        state.destroy_image(fsr_image);
        if (!state.create_image(fsr_image, DkImageFormat_RGBA8_Unorm, output_width, output_height, DkImageFlags_UsageRender))
            return false;
        fsr_image.slot = state.allocate_image_slot(fsr_image.view());
    }

    // FsrEasuConOffset
    const FsrParams easu_params{
        { { scale_x, scale_y, 0.5f * scale_x - 0.5f + static_cast<float>(viewport.offset_x), 0.5f * scale_y - 0.5f + static_cast<float>(viewport.offset_y) },
            { texel_x, texel_y, texel_x, -texel_y },
            { -texel_x, 2.0f * texel_y, texel_x, 2.0f * texel_y },
            { 0.0f, 4.0f * texel_y, 0.0f, 0.0f } },
        {}, {}
    };
    const DkCmdBuf cmd = state.cmd;
    const DkImageView upscaled_view = fsr_image.view();
    dkCmdBufBindRenderTarget(cmd, &upscaled_view, nullptr);
    const Area upscaled_area{ 0.0f, 0.0f, output_area.width, output_area.height };
    if (reduce)
        draw(fragment_shaders[3], slot, LINEAR_SAMPLER_SLOT, viewport, upscaled_area, output_width, output_height);
    else
        draw(fsr_easu_shader, slot, LINEAR_SAMPLER_SLOT, viewport, upscaled_area, output_width, output_height, &easu_params, sizeof(easu_params));

    const FsrParams rcas_params{
        { { sharpness } },
        { origin_x, origin_y }, {}
    };
    const Viewport upscaled{
        .offset_x = 0,
        .offset_y = 0,
        .width = output_width,
        .height = output_height,
        .texture_width = output_width,
        .texture_height = output_height
    };
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
    const DkImageView target_view = target->view();
    dkCmdBufBindRenderTarget(cmd, &target_view, nullptr);
    draw(fsr_rcas_shader, fsr_image.slot, NEAREST_SAMPLER_SLOT, upscaled, output_area, width, height, &rcas_params, sizeof(rcas_params));
    return true;
}

void ScreenRenderer::render(uint32_t slot, const Viewport &viewport) {
    if (!target || !shaders_loaded || viewport.texture_width == 0 || viewport.texture_height == 0)
        return;

    uint32_t src_slot = slot;
    Viewport src_viewport = viewport;
    const bool use_mako_smaa = state.mako_smaa_enabled.load(std::memory_order_relaxed);
    const bool use_mako_scaler = state.mako_scaler_enabled.load(std::memory_order_relaxed);
    if (use_mako_smaa || use_mako_scaler) {
        const DisplayRect rect = frame_rect();
        const uint32_t out_w = std::clamp(static_cast<uint32_t>(std::lround(rect.w)), 1U, width);
        const uint32_t out_h = std::clamp(static_cast<uint32_t>(std::lround(rect.h)), 1U, height);
        const float sharpness = static_cast<float>(state.mako_scaler_sharpness.load(std::memory_order_relaxed)) / 100.0f;
        if (mako_post.apply(use_mako_smaa, use_mako_scaler, sharpness, out_w, out_h, src_slot, src_viewport)) {
            const Area out_area{ static_cast<float>((width - out_w) / 2), static_cast<float>((height - out_h) / 2),
                static_cast<float>(out_w), static_cast<float>(out_h) };
            draw(fragment_shaders[0], src_slot, NEAREST_SAMPLER_SLOT, src_viewport, out_area, width, height);
            return;
        }
    }

    if (filter == Filter::Fsr && render_fsr(src_slot, src_viewport))
        return;

    const Shader *fragment_shader = &fragment_shaders[0];
    if (filter == Filter::Bicubic && fragment_shaders[1].status.load(std::memory_order_acquire) == ShaderStatus::Ready)
        fragment_shader = &fragment_shaders[1];
    else if (filter == Filter::Fxaa && fragment_shaders[2].status.load(std::memory_order_acquire) == ShaderStatus::Ready)
        fragment_shader = &fragment_shaders[2];
    const DisplayRect rect = frame_rect();
    if (filter == Filter::Bilinear && is_much_larger(src_viewport, rect.w, rect.h) && fragment_shaders[3].status.load(std::memory_order_acquire) == ShaderStatus::Ready)
        fragment_shader = &fragment_shaders[3];
    draw(*fragment_shader, src_slot, filter == Filter::Nearest ? NEAREST_SAMPLER_SLOT : LINEAR_SAMPLER_SLOT, src_viewport, { rect.x, rect.y, rect.w, rect.h }, width, height);
}

uint32_t ScreenRenderer::upload_frame(const void *pixels, uint32_t frame_width, uint32_t frame_height, uint32_t pitch) {
    if (!pixels || frame_width == 0 || frame_height == 0 || pitch < frame_width)
        return BLANK_IMAGE_SLOT;

    if (!vita_surface || vita_surface.width != frame_width || vita_surface.height != frame_height) {
        state.destroy_image(vita_surface);
        if (!state.create_image(vita_surface, DkImageFormat_RGBA8_Unorm, frame_width, frame_height, 0))
            return BLANK_IMAGE_SLOT;
        vita_surface.slot = state.allocate_image_slot(vita_surface.view());
    }

    const uint32_t size = pitch * 4 * (frame_height - 1) + frame_width * 4;
    DkGpuAddr address;
    uint8_t *const staging = state.rings[RING_STAGING].allocate(size, address);
    if (!staging)
        return BLANK_IMAGE_SLOT;
    memcpy(staging, pixels, size);

    const DkImageView view = vita_surface.view();
    const DkCopyBuf source{ address, pitch * 4, 0 };
    const DkImageRect rect{ 0, 0, 0, frame_width, frame_height, 1 };
    state.copy_barrier(true);
    dkCmdBufCopyBufferToImage(state.cmd, &source, &view, &rect, 0);
    return vita_surface.slot;
}

void ScreenRenderer::set_filter(const std::string_view &name) {
    if (name == "Nearest")
        filter = Filter::Nearest;
    else if (name == "Bicubic")
        filter = Filter::Bicubic;
    else if (name == "FXAA")
        filter = Filter::Fxaa;
    else if (name == "FSR")
        filter = Filter::Fsr;
    else
        filter = Filter::Bilinear;
}

void ScreenRenderer::apply_swap_interval(int interval) {
    if (applied_swap_interval == interval || !swapchain)
        return;
    applied_swap_interval = interval;
#ifdef __SWITCH2__
    // the swap interval of the library would withdraw the 120 Hz request
    nx2DisplayApply(interval);
#else
    dkSwapchainSetSwapInterval(swapchain, interval);
#endif
}

void ScreenRenderer::set_vsync(bool enable) {
    swap_interval = enable ? 1 : 0;
    apply_swap_interval(swap_interval);
}

bool ScreenRenderer::show_image(const DkImage &image) {
    const int index = acquire_image();
    if (index < 0)
        return false;

    DkImageView source;
    dkImageViewDefaults(&source, &image);
    const DkImageView destination = images[index].view();
    const DkImageRect rect{ 0, 0, 0, width, height, 1 };
    dkCmdBufBarrier(state.cmd, DkBarrier_Full, DkInvalidateFlags_Image);
    state.blit_barrier();
    dkCmdBufBlitImage(state.cmd, &source, &rect, &destination, &rect, DkBlitFlag_FilterNearest, 0);
    state.submit();
    if (!state.queue_usable())
        return false;
    dkQueuePresentImage(state.queue, swapchain, index);
    return true;
}

void ScreenRenderer::swap_window() {
    if (!target)
        return;

    target = nullptr;
    if (image_index < 0) {
        frame_generation.present(is_new_frame, [this](const DkImage &image) {
            // generated frames are shown for one refresh
            apply_swap_interval(frame_generation.is_generating() ? 1 : swap_interval);
            return show_image(image);
        });
        return;
    }

    if (is_new_frame)
        frame_generation.observe_frame();
    apply_swap_interval(swap_interval);
    const int presented = image_index;
    image_index = -1;
    state.submit();
    if (state.queue_usable())
        dkQueuePresentImage(state.queue, swapchain, presented);
}

void DKState::render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) {
    // the last frame is shown again while the game is paused or behind a dialog
    bool dialog_running = false;
    if (common_dialog) {
        const std::lock_guard dialog_lock(common_dialog->mutex);
        dialog_running = common_dialog->type != NO_DIALOG && common_dialog->status == SCE_COMMON_DIALOG_STATUS_RUNNING;
    }
    screen_renderer.is_new_frame = should_display && !dialog_running && !paused.load(std::memory_order_relaxed);

    // we are displaying this frame, wait for a new one
    should_display = false;

    DisplayFrameInfo frame;
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        frame = display.next_rendered_frame;
    }

    update_overlays();
    bool has_overlays = false;
    if (overlay_manager) {
        overlay_manager->lock_shared();
        has_overlays = overlay_manager->has_visible();
        overlay_manager->unlock_shared();
    }

    if (!frame.base && !has_overlays)
        return;

    if (!screen_renderer.acquire_target())
        return;

    // store viewport for touch
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        display.viewport_frame_size = frame.image_size;
        display.viewport_drawable_w = static_cast<int>(screen_renderer.width);
        display.viewport_drawable_h = static_cast<int>(screen_renderer.height);
        const DisplayRect rect = display_rect(display_aspect_ratio(frame.image_size.x, frame.image_size.y), screen_renderer.width, screen_renderer.height);
        display.viewport_x = rect.x;
        display.viewport_y = rect.y;
        display.viewport_w = rect.w;
        display.viewport_h = rect.h;
    }

    if (has_overlays)
        overlay_renderer.prepare(*overlay_manager, display.viewport_w, display.viewport_h);

    uint32_t slot = BLANK_IMAGE_SLOT;
    Viewport viewport{};
    if (frame.base) {
        viewport.width = static_cast<uint32_t>(frame.image_size.x * res_multiplier);
        viewport.height = static_cast<uint32_t>(frame.image_size.y * res_multiplier);
        slot = surface_cache.sourcing_color_surface_for_presentation(frame.base, frame.pitch, viewport);

        if (slot == BLANK_IMAGE_SLOT && frame.image_size.x > 0 && frame.image_size.y > 0 && frame.pitch >= static_cast<uint32_t>(frame.image_size.x)) {
            const uint32_t frame_width = static_cast<uint32_t>(frame.image_size.x);
            const uint32_t frame_height = static_cast<uint32_t>(frame.image_size.y);
            const uint64_t size = uint64_t(frame.pitch) * 4 * (frame_height - 1) + uint64_t(frame_width) * 4;
            if (size <= rings[RING_STAGING].size() / 2 && is_valid_addr_range_size(mem, frame.base.address(), static_cast<uint32_t>(size)))
                slot = screen_renderer.upload_frame(frame.base.get(mem), frame_width, frame_height, frame.pitch);
            viewport = {
                .offset_x = 0,
                .offset_y = 0,
                .width = frame_width,
                .height = frame_height,
                .texture_width = frame_width,
                .texture_height = frame_height
            };
        }
    }

    screen_renderer.begin_frame();
    if (frame.base && slot != BLANK_IMAGE_SLOT) {
        screen_renderer.frame_aspect = display_aspect_ratio(frame.image_size.x, frame.image_size.y);
        screen_renderer.render(slot, viewport);
    }

    if (has_overlays) {
        overlay_renderer.render(screen_renderer.width, screen_renderer.height,
            display.viewport_x, display.viewport_y, display.viewport_w, display.viewport_h);
    }
}

void DKState::swap_window() {
    const int vsync = pending_vsync.exchange(-1, std::memory_order_relaxed);
    if (vsync >= 0)
        screen_renderer.set_vsync(vsync != 0);

    screen_renderer.swap_window();
}

} // namespace renderer::deko3d
