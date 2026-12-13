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
// Copyright RPCS3
// SPDX-License-Identifier: GPL-2.0
// Code heavily referenced/taken from https://github.com/RPCS3/rpcs3/tree/master/rpcs3/Emu/RSX/Overlays

#include <renderer/deko3d/overlay_renderer.h>
#include <renderer/deko3d/state.h>

#include <overlay/compiled_resource.h>
#include <overlay/controls.h>
#include <overlay/display_manager.h>
#include <overlay/font.h>
#include <util/log.h>

#include <deko3d.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace renderer::deko3d {

static constexpr float VIRTUAL_WIDTH = 960.f;
static constexpr float VIRTUAL_HEIGHT = 544.f;

static constexpr uint32_t MIPMAP_SIZE_THRESHOLD = 256;

static constexpr uint32_t FONT_SAMPLER_SLOT = OVERLAY_SAMPLER_SLOT;
static constexpr uint32_t IMAGE_SAMPLER_SLOT = OVERLAY_SAMPLER_SLOT + 1;

// not used by the draws of the game
static constexpr uint32_t PARAMS_BINDING = 2;

struct OverlayParams {
    float ui_scale[4];
    float albedo[4];
    float viewport[4];
    float clip_bounds[4];
    uint32_t vertex_config;
    uint32_t fragment_config;
    float timestamp;
    float blur_intensity;
    float sdf_params[4];
    float sdf_origin[4];
    float sdf_border_color[4];
};
static_assert(sizeof(OverlayParams) == 128);

static constexpr uint32_t PARAMS_SIZE = (sizeof(OverlayParams) + DK_UNIFORM_BUF_ALIGNMENT - 1) & ~(DK_UNIFORM_BUF_ALIGNMENT - 1);

static const char *const vertex_source = R"(#version 460

layout(location = 0) in vec4 in_pos; // xy = position, zw = texcoord

layout(location = 0) out vec2 tc0;
layout(location = 1) out vec4 color;
layout(location = 2) out vec4 clip_rect;

layout(std140, binding = 2) uniform OverlayParams {
    vec4 ui_scale;
    vec4 albedo;
    vec4 viewport;
    vec4 clip_bounds;
    uint vertex_config;
    uint fragment_config;
    float timestamp;
    float blur_intensity;
    vec4 sdf_params;
    vec4 sdf_origin;
    vec4 sdf_border_color;
} pc;

vec2 snap_to_grid(vec2 normalized) {
    return floor(normalized * pc.viewport.xy + vec2(0.5)) / pc.viewport.xy;
}

vec4 clip_to_ndc(vec4 coord, bool flip_vertically) {
    vec4 ret = (coord * pc.ui_scale.zwzw) / pc.ui_scale.xyxy;
    if (flip_vertically) ret.yw = 1.0 - ret.yw;
    return ret;
}

vec4 ndc_to_window(vec4 coord) {
    return coord * pc.viewport.xyxy + pc.viewport.zwzw;
}

vec4 make_aabb(vec4 coords) {
    vec4 result = coords;
    if (coords.x > coords.z) {
        result.xz = coords.zx;
    }
    if (coords.y > coords.w) {
        result.yw = coords.wy;
    }
    return result;
}

void main() {
    bool no_vertex_snap = (pc.vertex_config & 1u) != 0u;
    bool flip_vertically = (pc.vertex_config & 2u) != 0u;

    tc0.xy = in_pos.zw;
    color = pc.albedo;
    clip_rect = make_aabb(ndc_to_window(clip_to_ndc(pc.clip_bounds, flip_vertically)));

    vec4 pos = vec4(clip_to_ndc(in_pos, flip_vertically).xy, 0.5, 1.0);

    if (!no_vertex_snap) {
        pos.xy = snap_to_grid(pos.xy);
    }

    gl_Position = (pos + pos) - 1.0;
}
)";

static const char *const fragment_source = R"(#version 460

#define SAMPLER_MODE_NONE      0u
#define SAMPLER_MODE_FONT2D    1u
#define SAMPLER_MODE_FONT3D    2u
#define SAMPLER_MODE_TEXTURE2D 3u

#define SDF_DISABLED  0u
#define SDF_ELLIPSE   1u
#define SDF_BOX       2u
#define SDF_ROUND_BOX 3u

layout(binding = 0) uniform sampler2D fs0;
layout(binding = 1) uniform sampler2DArray fs1;

layout(location = 0) in vec2 tc0;
layout(location = 1) in vec4 color;
layout(location = 2) in vec4 clip_rect;

layout(location = 0) out vec4 ocol;

layout(std140, binding = 2) uniform OverlayParams {
    vec4 ui_scale;
    vec4 albedo;
    vec4 viewport;
    vec4 clip_bounds;
    uint vertex_config;
    uint fragment_config;
    float timestamp;
    float blur_intensity;
    vec4 sdf_params;
    vec4 sdf_origin;
    vec4 sdf_border_color;
} pc;

vec4 SDF_blend(float sd, float border_width, vec4 inner_color, vec4 border_color, vec4 outer_color) {
    float fw = fwidth(sd);
    float a = smoothstep(-border_width + fw, -border_width - fw, sd);
    float b = smoothstep(fw, -fw, sd);
    vec4 c = mix(outer_color, border_color, b);
    c = mix(c, inner_color, a);
    return c;
}

float SDF_fn(uint sdf) {
    vec2 p = floor(gl_FragCoord.xy) - pc.sdf_origin.xy;
    vec2 hs = pc.sdf_params.xy;
    float r = pc.sdf_params.z;
    vec2 v;

    switch (sdf) {
    case SDF_ELLIPSE:
        return (length(p / hs) - 1.0) * length(hs);
    case SDF_BOX:
        v = abs(p) - hs;
        return length(max(v, 0.0)) + min(max(v.x, v.y), 0.0);
    case SDF_ROUND_BOX:
        v = abs(p) - (hs - r);
        return length(max(v, 0.0)) + min(max(v.x, v.y), 0.0) - r;
    default:
        return -1.0;
    }
}

vec4 blur_sample(sampler2D tex, vec2 coord, vec2 tex_offset) {
    vec2 coords[9];
    coords[0] = coord - tex_offset;
    coords[1] = coord + vec2(0.0, -tex_offset.y);
    coords[2] = coord + vec2(tex_offset.x, -tex_offset.y);
    coords[3] = coord + vec2(-tex_offset.x, 0.0);
    coords[4] = coord;
    coords[5] = coord + vec2(tex_offset.x, 0.0);
    coords[6] = coord + vec2(-tex_offset.x, tex_offset.y);
    coords[7] = coord + vec2(0.0, tex_offset.y);
    coords[8] = coord + tex_offset;

    float weights[9] = float[9](
        1.0, 2.0, 1.0,
        2.0, 4.0, 2.0,
        1.0, 2.0, 1.0
    );

    vec4 blurred = vec4(0.0);
    for (int n = 0; n < 9; ++n) {
        blurred += texture(tex, coords[n]) * weights[n];
    }

    return blurred / 16.0;
}

vec4 sample_image(sampler2D tex, vec2 coord, float blur_str) {
    vec4 original = texture(tex, coord);
    if (blur_str == 0.0) return original;

    vec2 constraints = 1.0 / vec2(640.0, 360.0);
    vec2 res_offset = 1.0 / vec2(textureSize(fs0, 0));
    vec2 tex_offset = max(res_offset, constraints);

    vec4 blur0 = blur_sample(tex, coord + vec2(-res_offset.x, 0.0), tex_offset);
    vec4 blur1 = blur_sample(tex, coord + vec2(res_offset.x, 0.0), tex_offset);
    vec4 blur2 = blur_sample(tex, coord + vec2(0.0, res_offset.y), tex_offset);

    vec4 blurred = (blur0 + blur1 + blur2) / 3.0;
    return mix(original, blurred, blur_str);
}

void main() {
    bool clip_fragments = (pc.fragment_config & 1u) != 0u;
    bool use_pulse_glow = (pc.fragment_config & 2u) != 0u;
    uint sampler_mode = (pc.fragment_config >> 2u) & 3u;
    uint sdf = (pc.fragment_config >> 4u) & 3u;
    bool use_gloss = (pc.fragment_config & 64u) != 0u;
    bool use_btn_gloss = (pc.fragment_config & 128u) != 0u;

    if (clip_fragments) {
        if (gl_FragCoord.x < clip_rect.x || gl_FragCoord.x > clip_rect.z ||
            gl_FragCoord.y < clip_rect.y || gl_FragCoord.y > clip_rect.w) {
            discard;
        }
    }

    vec4 diff_color = color;
    if (use_pulse_glow) {
        diff_color.a *= (sin(pc.timestamp) + 1.0) * 0.5;
    }

    if (use_gloss) {
        float gloss_h = pc.sdf_params.x;
        float feather = pc.sdf_params.y;
        float opacity = pc.sdf_params.z;
        float u = tc0.x;
        float v = tc0.y;

        float g = v < gloss_h ? pow((gloss_h - v) / gloss_h, 1.8) : 0.0;

        float s = smoothstep(0.0, feather, u) * (1.0 - smoothstep(1.0 - feather, 1.0, u));

        diff_color = vec4(1.0, 1.0, 1.0, g * s * opacity);
    }

    if (use_btn_gloss) {
        float u = tc0.x;
        float v = tc0.y;

        float glossH, opacity, bottomOpacity, curveLift, aspect, rFrac;
        bool combined = (sdf != SDF_DISABLED);

        if (combined) {
            glossH = pc.sdf_origin.z;
            float packedVal = pc.sdf_origin.w;
            opacity = floor(packedVal) / 100.0;
            bottomOpacity = fract(packedVal);
            aspect = pc.sdf_params.x / max(pc.sdf_params.y, 0.001);
            rFrac = pc.sdf_params.z / max(pc.sdf_params.y, 0.001);
            curveLift = glossH * 0.3;
        } else {
            glossH = pc.sdf_params.x;
            curveLift = pc.sdf_params.y;
            opacity = pc.sdf_params.z;
            rFrac = pc.sdf_params.w;
            aspect = pc.sdf_origin.x;
            bottomOpacity = pc.sdf_origin.y;
        }

        float u_edge = min(u, 1.0 - u);
        float edge_frac = max(rFrac / (2.0 * max(aspect, 0.001)), 0.08);
        float edge_t = smoothstep(0.0, edge_frac, u_edge);
        float boundary = glossH - (1.0 - edge_t) * curveLift;

        float g = 0.0;
        if (v < boundary) {
            float t = v / boundary;
            g = 1.0 - 0.6 * t - 0.4 * t * t;
        }

        float bzone = 0.15;
        float bt = max(0.0, (v - (1.0 - bzone)) / bzone);
        float bottom_g = bt * bt * bottomOpacity;

        float total = max(g * opacity, bottom_g);

        if (combined) {
            diff_color = vec4(diff_color.rgb + vec3(total), diff_color.a + total);
        } else {
            vec2 p = vec2((u - 0.5) * 2.0 * aspect, (v - 0.5) * 2.0);
            vec2 hs = vec2(aspect, 1.0);
            vec2 q = abs(p) - (hs - rFrac);
            float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - rFrac;
            float mask = 1.0 - smoothstep(-fwidth(d) * 1.5, fwidth(d) * 1.5, d);
            diff_color = vec4(1.0, 1.0, 1.0, total * mask);
        }
    }

    if (sdf != SDF_DISABLED) {
        float border_w = pc.sdf_params.w;
        float d = SDF_fn(sdf);
        diff_color = SDF_blend(d, border_w, diff_color, pc.sdf_border_color, vec4(pc.sdf_border_color.rgb, 0.0));
    }

    switch (sampler_mode) {
    case SAMPLER_MODE_FONT2D:
        ocol = texture(fs0, tc0).rrrr * diff_color;
        break;
    case SAMPLER_MODE_FONT3D:
        ocol = texture(fs1, vec3(tc0.x, fract(tc0.y), trunc(tc0.y))).rrrr * diff_color;
        break;
    case SAMPLER_MODE_TEXTURE2D:
        ocol = sample_image(fs0, tc0, pc.blur_intensity).rgba * diff_color;
        break;
    default:
        ocol = diff_color;
        break;
    }
}
)";

struct OverlayRenderer::Data {
    DKState *state = nullptr;

    Shader vertex_shader;
    Shader fragment_shader;

    struct FontAtlasEntry {
        Image image;
        // the pages uploaded so far, of the ones the font has and the image has room for
        uint32_t layers = 0;
        uint32_t pages = 0;
        uint32_t capacity = 0;
    };
    std::unordered_map<const overlay::font *, FontAtlasEntry> font_atlas_cache;

    std::vector<Image> icon_images;
    std::unordered_map<const void *, Image> raw_image_cache;

    // for the samplers a command does not use
    Image dummy_texture;
    Image dummy_texture_array;

    overlay::resource_config resources;
    bool resources_loaded = false;

    // the GPU has to drop its copy of the image table
    bool descriptors_written = false;

    struct PreparedView {
        std::shared_ptr<overlay::overlay> view;
        overlay::compiled_resource compiled;
    };
    std::vector<PreparedView> prepared_views;

    bool create_dummy(Image &image, uint32_t array_layers);
    void upload_font(const overlay::font *f);
    void upload_image(const overlay::image_info_base *img, Image &dst);
    void invalidate_descriptors();
    void draw_command(const overlay::compiled_resource::command &draw_cmd,
        float viewport_w, float viewport_h,
        float viewport_x, float viewport_y,
        DkResHandle (&bound_textures)[2]);
};

OverlayRenderer::OverlayRenderer()
    : data(std::make_unique<Data>()) {
}

// what destroy() did not free goes with the device
OverlayRenderer::~OverlayRenderer() = default;

bool OverlayRenderer::Data::create_dummy(Image &image, uint32_t array_layers) {
    if (!state->create_image(image, DkImageFormat_RGBA8_Unorm, 1, 1, 0, 1, false, array_layers))
        return false;

    // constant swizzle, the texels are never written
    DkImageView view = image.view();
    view.type = array_layers ? DkImageType_2DArray : DkImageType_2D;
    for (auto &component : view.swizzle)
        component = DkImageSwizzle_One;
    image.slot = state->allocate_image_slot(view);
    descriptors_written = true;
    return true;
}

void OverlayRenderer::Data::invalidate_descriptors() {
    if (!descriptors_written)
        return;
    dkCmdBufBarrier(state->cmd, DkBarrier_None, DkInvalidateFlags_Descriptors);
    descriptors_written = false;
}

bool OverlayRenderer::init(DKState &state) {
    Data &d = *data;
    d.state = &state;

    const bool vertex_loaded = state.shader_cache.load_builtin(d.vertex_shader, "overlay-vert-1", vertex_source, DkStage_Vertex);
    const bool fragment_loaded = state.shader_cache.load_builtin(d.fragment_shader, "overlay-frag-1", fragment_source, DkStage_Fragment);
    if (!vertex_loaded || !fragment_loaded) {
        LOG_ERROR("Failed to compile the overlay shaders");
        d.state = nullptr;
        return false;
    }

    DkSampler sampler;
    dkSamplerDefaults(&sampler);
    sampler.minFilter = DkFilter_Linear;
    sampler.magFilter = DkFilter_Linear;
    sampler.mipFilter = DkMipFilter_Nearest;
    sampler.wrapMode[0] = DkWrapMode_ClampToEdge;
    sampler.wrapMode[1] = DkWrapMode_ClampToEdge;
    sampler.wrapMode[2] = DkWrapMode_ClampToEdge;
    sampler.lodClampMax = 0.0f;
    state.write_sampler(FONT_SAMPLER_SLOT, sampler);

    sampler.mipFilter = DkMipFilter_Linear;
    sampler.lodClampMax = 1000.0f;
    state.write_sampler(IMAGE_SAMPLER_SLOT, sampler);

    if (!d.create_dummy(d.dummy_texture, 0) || !d.create_dummy(d.dummy_texture_array, 1)) {
        LOG_ERROR("Failed to create the overlay dummy textures");
        destroy();
        return false;
    }

    d.descriptors_written = true;
    d.invalidate_descriptors();

    return true;
}

void OverlayRenderer::destroy() {
    Data &d = *data;
    if (!d.state)
        return;

    DKState &state = *d.state;

    for (auto &[ptr, entry] : d.font_atlas_cache)
        state.destroy_image(entry.image);
    d.font_atlas_cache.clear();

    for (auto &img : d.icon_images)
        state.destroy_image(img);
    d.icon_images.clear();

    for (auto &[ptr, img] : d.raw_image_cache)
        state.destroy_image(img);
    d.raw_image_cache.clear();

    state.destroy_image(d.dummy_texture);
    state.destroy_image(d.dummy_texture_array);

    d.prepared_views.clear();

    d.resources.free_resources();
    d.resources_loaded = false;

    d.state = nullptr;
}

void OverlayRenderer::Data::upload_font(const overlay::font *f) {
    if (!f)
        return;

    const auto dims = f->get_glyph_data_dimensions();
    if (dims.depth == 0)
        return;

    auto &entry = font_atlas_cache[f];
    entry.pages = dims.depth;

    if (entry.image && entry.layers == dims.depth)
        return;

    if (!entry.image || entry.capacity < dims.depth) {
        state->destroy_image(entry.image);
        entry.layers = 0;
        // Korean, Japanese and Chinese texts use tens of pages and add them one at a time,
        // so there is room for more. The other languages fit in one or two.
        entry.capacity = dims.depth <= 2 ? dims.depth : (dims.depth + 7) & ~7U;
        if (!state->create_image(entry.image, DkImageFormat_R8_Unorm, dims.width, dims.height, 0, 1, false, entry.capacity)) {
            LOG_ERROR("Could not create the overlay font atlas ({} pages)", entry.capacity);
            entry.capacity = 0;
            return;
        }

        DkImageView view = entry.image.view();
        view.type = DkImageType_2DArray;
        view.swizzle[0] = view.swizzle[1] = view.swizzle[2] = view.swizzle[3] = DkImageSwizzle_Red;
        entry.image.slot = state->allocate_image_slot(view);
        descriptors_written = true;
    }

    // a page never changes once it is listed
    const size_t page_size = static_cast<size_t>(dims.width) * dims.height;
    const DkImageView copy_view = entry.image.view();
    for (uint32_t layer = entry.layers; layer < dims.depth; ++layer) {
        DkGpuAddr address;
        uint8_t *const staging = state->rings[RING_STAGING].allocate(static_cast<uint32_t>(page_size), address);
        if (!staging) {
            LOG_ERROR("No staging memory for the overlay font atlas");
            // the rest is retried next frame
            return;
        }
        memcpy(staging, f->get_glyph_page(layer), page_size);

        const DkCopyBuf source{ address, 0, 0 };
        const DkImageRect rect{ 0, 0, layer, dims.width, dims.height, 1 };
        state->copy_barrier(true);
        dkCmdBufCopyBufferToImage(state->cmd, &source, &copy_view, &rect, 0);
        entry.layers = layer + 1;
    }
}

void OverlayRenderer::Data::upload_image(const overlay::image_info_base *img, Image &dst) {
    if (!img || !img->get_data() || img->w <= 0 || img->h <= 0)
        return;

    const DkImageFormat fmt = (img->channels == 4) ? DkImageFormat_RGBA8_Unorm : DkImageFormat_R8_Unorm;
    const uint32_t bytes_per_pixel = (img->channels == 4) ? 4 : 1;
    const uint32_t w = static_cast<uint32_t>(img->w);
    const uint32_t h = static_cast<uint32_t>(img->h);
    const bool need_mipmaps = std::max(w, h) > MIPMAP_SIZE_THRESHOLD;
    const uint32_t mip_levels = need_mipmaps
        ? static_cast<uint32_t>(std::floor(std::log2(std::max(w, h)))) + 1
        : 1;

    const uint32_t data_size = w * h * bytes_per_pixel;
    DkGpuAddr address;
    uint8_t *const staging = state->rings[RING_STAGING].allocate(data_size, address);
    if (!staging) {
        LOG_ERROR("No staging memory for a {}x{} overlay image", w, h);
        return;
    }
    memcpy(staging, img->get_data(), data_size);

    if (dst && (dst.width != w || dst.height != h || dst.format != fmt))
        state->destroy_image(dst);

    if (!dst) {
        if (!state->create_image(dst, fmt, w, h, need_mipmaps ? DkImageFlags_Usage2DEngine : 0, mip_levels)) {
            LOG_ERROR("Could not create a {}x{} overlay image", w, h);
            return;
        }
        DkImageView view = dst.view();
        view.type = DkImageType_2D;
        dst.slot = state->allocate_image_slot(view);
        descriptors_written = true;
    }

    DkImageView level_view = dst.view();
    level_view.mipLevelOffset = 0;
    level_view.mipLevelCount = 1;
    const DkCopyBuf source{ address, 0, 0 };
    const DkImageRect rect{ 0, 0, 0, w, h, 1 };
    state->copy_barrier(true);
    dkCmdBufCopyBufferToImage(state->cmd, &source, &level_view, &rect, 0);

    uint32_t mip_w = w, mip_h = h;
    for (uint32_t level = 1; level < mip_levels; ++level) {
        const uint32_t next_w = std::max(mip_w / 2, 1u);
        const uint32_t next_h = std::max(mip_h / 2, 1u);

        DkImageView src_view = dst.view();
        src_view.mipLevelOffset = static_cast<uint8_t>(level - 1);
        src_view.mipLevelCount = 1;
        DkImageView dst_view = dst.view();
        dst_view.mipLevelOffset = static_cast<uint8_t>(level);
        dst_view.mipLevelCount = 1;
        const DkImageRect src_rect{ 0, 0, 0, mip_w, mip_h, 1 };
        const DkImageRect dst_rect{ 0, 0, 0, next_w, next_h, 1 };

        state->blit_barrier();
        dkCmdBufBlitImage(state->cmd, &src_view, &src_rect, &dst_view, &dst_rect, DkBlitFlag_FilterLinear, 0);

        mip_w = next_w;
        mip_h = next_h;
    }

    img->dirty = false;
}

void OverlayRenderer::Data::draw_command(const overlay::compiled_resource::command &draw_cmd,
    float viewport_w, float viewport_h,
    float viewport_x, float viewport_y,
    DkResHandle (&bound_textures)[2]) {
    if (draw_cmd.verts.empty())
        return;

    const auto &config = draw_cmd.config;
    const DkCmdBuf cmd = state->cmd;

    const uint32_t data_size = static_cast<uint32_t>(draw_cmd.verts.size() * sizeof(overlay::vertex));
    DkGpuAddr vertex_address;
    uint8_t *const vertices = state->rings[RING_VERTEX].allocate(data_size, vertex_address);
    DkGpuAddr params_address;
    uint8_t *const params_data = vertices ? state->rings[RING_UNIFORM].allocate(PARAMS_SIZE, params_address) : nullptr;
    if (!params_data) {
        LOG_ERROR_ONCE("No ring memory for an overlay draw");
        return;
    }
    memcpy(vertices, draw_cmd.verts.data(), data_size);

    uint32_t tex_2d_slot = dummy_texture.slot;
    uint32_t tex_array_slot = dummy_texture_array.slot;

    const uint8_t ref = config.texture_ref;
    if (ref == overlay::image_resource_none
        || ref == overlay::game_icon
        || ref == overlay::backbuffer) {
    } else if (config.font_ref) {
        auto it = font_atlas_cache.find(config.font_ref);
        if (it != font_atlas_cache.end()) {
            const FontAtlasEntry &atlas = it->second;
            // a text with a page that could not be uploaded yet waits for the next frame
            if (atlas.layers < atlas.pages
                && std::ranges::any_of(draw_cmd.verts, [&](const overlay::vertex &vertex) { return vertex[3] >= static_cast<float>(atlas.layers); }))
                return;
            if (atlas.layers)
                tex_array_slot = atlas.image.slot;
        }
    } else if (ref == overlay::raw_image && config.external_data_ref) {
        auto it = raw_image_cache.find(config.external_data_ref);
        if (it != raw_image_cache.end() && it->second)
            tex_2d_slot = it->second.slot;
    } else {
        const size_t idx = static_cast<size_t>(ref - 1);
        if (idx < icon_images.size() && icon_images[idx])
            tex_2d_slot = icon_images[idx].slot;
    }

    const DkResHandle textures[2] = {
        dkMakeTextureHandle(tex_2d_slot, IMAGE_SAMPLER_SLOT),
        dkMakeTextureHandle(tex_array_slot, FONT_SAMPLER_SLOT),
    };
    if (textures[0] != bound_textures[0] || textures[1] != bound_textures[1]) {
        dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, textures, 2);
        bound_textures[0] = textures[0];
        bound_textures[1] = textures[1];
    }

    OverlayParams pc{};

    pc.ui_scale[0] = VIRTUAL_WIDTH;
    pc.ui_scale[1] = VIRTUAL_HEIGHT;
    pc.ui_scale[2] = 1.f;
    pc.ui_scale[3] = 1.f;

    pc.albedo[0] = config.color.r;
    pc.albedo[1] = config.color.g;
    pc.albedo[2] = config.color.b;
    pc.albedo[3] = config.color.a;

    pc.viewport[0] = viewport_w;
    pc.viewport[1] = viewport_h;
    pc.viewport[2] = viewport_x;
    pc.viewport[3] = viewport_y;

    pc.clip_bounds[0] = config.clip_rect.x1;
    pc.clip_bounds[1] = config.clip_rect.y1;
    pc.clip_bounds[2] = config.clip_rect.x2;
    pc.clip_bounds[3] = config.clip_rect.y2;

    uint32_t vert_cfg = 0;
    if (config.disable_vertex_snap)
        vert_cfg |= 1u;
    pc.vertex_config = vert_cfg;

    uint32_t frag_cfg = 0;
    if (config.clip_region)
        frag_cfg |= 1u;
    if (config.pulse_glow)
        frag_cfg |= 2u;

    uint32_t sampler_mode = 0;
    if (config.font_ref) {
        sampler_mode = 2;
    } else if (config.texture_ref == overlay::font_file) {
        sampler_mode = 1;
    } else if (config.texture_ref != overlay::image_resource_none
        && config.texture_ref != overlay::game_icon
        && config.texture_ref != overlay::backbuffer) {
        sampler_mode = 3;
    }
    frag_cfg |= (sampler_mode & 3u) << 2u;

    const bool is_sdf = config.active_effect == overlay::compiled_resource::effect_type::sdf
        && config.effect.sdf.func != overlay::sdf_function::none;
    const bool is_gloss = config.active_effect == overlay::compiled_resource::effect_type::gloss;
    const bool is_btn_gloss = config.active_effect == overlay::compiled_resource::effect_type::btn_gloss;
    const bool has_sdf_btn_gloss = is_sdf && config.effect.sdf.btn_gloss_height > 0.f;

    uint32_t sdf_type = is_sdf ? static_cast<uint32_t>(config.effect.sdf.func) : 0u;
    frag_cfg |= (sdf_type & 3u) << 4u;
    if (is_gloss)
        frag_cfg |= 64u;
    if (is_btn_gloss || has_sdf_btn_gloss)
        frag_cfg |= 128u;
    pc.fragment_config = frag_cfg;

    pc.timestamp = config.get_sinus_value();

    pc.blur_intensity = static_cast<float>(config.blur_strength);

    // from virtual space to pixels
    if (is_sdf) {
        auto sdf = config.effect.sdf;
        overlay::areaf target_vp;
        target_vp.x1 = viewport_x;
        target_vp.y1 = viewport_y;
        target_vp.x2 = viewport_x + viewport_w;
        target_vp.y2 = viewport_y + viewport_h;
        sdf.transform(target_vp, { VIRTUAL_WIDTH, VIRTUAL_HEIGHT });

        pc.sdf_params[0] = sdf.hx;
        pc.sdf_params[1] = sdf.hy;
        pc.sdf_params[2] = sdf.br;
        pc.sdf_params[3] = sdf.bw;
        pc.sdf_origin[0] = sdf.cx;
        pc.sdf_origin[1] = sdf.cy;
        // btn_gloss parameters packed in sdf_origin[2..3] when both are active
        if (has_sdf_btn_gloss) {
            pc.sdf_origin[2] = sdf.btn_gloss_height;
            pc.sdf_origin[3] = std::round(sdf.btn_gloss_opacity * 100.f) + sdf.btn_gloss_bottom_opacity;
        }
        pc.sdf_border_color[0] = sdf.border_color.r;
        pc.sdf_border_color[1] = sdf.border_color.g;
        pc.sdf_border_color[2] = sdf.border_color.b;
        pc.sdf_border_color[3] = sdf.border_color.a;
    } else if (is_gloss) {
        const auto &g = config.effect.gloss;
        pc.sdf_params[0] = g.height;
        pc.sdf_params[1] = g.feather;
        pc.sdf_params[2] = g.opacity;
    } else if (is_btn_gloss) {
        const auto &bg = config.effect.btn_gloss;
        pc.sdf_params[0] = bg.height;
        pc.sdf_params[1] = bg.curve_lift;
        pc.sdf_params[2] = bg.opacity;
        pc.sdf_params[3] = bg.border_radius_frac;
        pc.sdf_origin[0] = bg.aspect;
        pc.sdf_origin[1] = bg.bottom_opacity;
    }

    memcpy(params_data, &pc, sizeof(pc));
    dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, PARAMS_BINDING, params_address, PARAMS_SIZE);
    dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, PARAMS_BINDING, params_address, PARAMS_SIZE);

    dkCmdBufBindVtxBuffer(cmd, 0, vertex_address, data_size);

    state->draw_barrier();

    switch (config.primitives) {
    case overlay::primitive_type::quad_list: {
        const uint32_t vert_count = static_cast<uint32_t>(draw_cmd.verts.size());
        const uint32_t num_quads = vert_count / 4;
        for (uint32_t i = 0; i < num_quads; ++i) {
            dkCmdBufDraw(cmd, DkPrimitive_TriangleStrip, 4, 1, i * 4, 0);
        }
        break;
    }
    case overlay::primitive_type::triangle_strip:
        dkCmdBufDraw(cmd, DkPrimitive_TriangleStrip, static_cast<uint32_t>(draw_cmd.verts.size()), 1, 0, 0);
        break;
    case overlay::primitive_type::line_list:
        dkCmdBufDraw(cmd, DkPrimitive_Lines, static_cast<uint32_t>(draw_cmd.verts.size()), 1, 0, 0);
        break;
    case overlay::primitive_type::line_strip:
        dkCmdBufDraw(cmd, DkPrimitive_LineStrip, static_cast<uint32_t>(draw_cmd.verts.size()), 1, 0, 0);
        break;
    case overlay::primitive_type::triangle_fan:
        dkCmdBufDraw(cmd, DkPrimitive_TriangleFan, static_cast<uint32_t>(draw_cmd.verts.size()), 1, 0, 0);
        break;
    }
}

void OverlayRenderer::prepare(const overlay::display_manager &manager, float viewport_w, float viewport_h) {
    Data &d = *data;
    d.prepared_views.clear();

    if (!d.state)
        return;

    DKState &state = *d.state;
    // uploads are recorded right after their staging memory is allocated
    const bool was_held = state.draw_data_held;
    state.hold_draw_data();

    manager.lock_shared();

    for (const auto &view : manager.get_views()) {
        if (!view || !view->visible.load())
            continue;

        view->set_render_viewport(
            static_cast<uint16_t>(std::min<uint32_t>(static_cast<uint32_t>(viewport_w), UINT16_MAX)),
            static_cast<uint16_t>(std::min<uint32_t>(static_cast<uint32_t>(viewport_h), UINT16_MAX)));

        auto compiled = view->get_compiled();

        for (const auto &draw_cmd : compiled.draw_commands) {
            const auto &config = draw_cmd.config;

            if (config.font_ref) {
                d.upload_font(config.font_ref);
            } else if (config.texture_ref == overlay::raw_image && config.external_data_ref) {
                auto &img = d.raw_image_cache[config.external_data_ref];
                const auto *info = static_cast<const overlay::image_info_base *>(config.external_data_ref);
                if (!img || info->dirty)
                    d.upload_image(info, img);
            } else if (config.texture_ref > 0
                && config.texture_ref != overlay::font_file
                && config.texture_ref != overlay::game_icon
                && config.texture_ref != overlay::backbuffer
                && config.texture_ref < overlay::raw_image) {
                if (!d.resources_loaded) {
                    d.resources.load_files();
                    d.resources_loaded = true;
                    for (auto &icon : d.icon_images)
                        state.destroy_image(icon);
                    d.icon_images.clear();
                }
                const size_t idx = static_cast<size_t>(config.texture_ref - 1);
                if (idx < d.resources.texture_raw_data.size()) {
                    if (d.icon_images.size() <= idx)
                        d.icon_images.resize(idx + 1);
                    auto &icon = d.icon_images[idx];
                    const auto *info = d.resources.texture_raw_data[idx].get();
                    if (info && (!icon || info->dirty))
                        d.upload_image(info, icon);
                }
            }
        }

        d.prepared_views.push_back({ view, std::move(compiled) });
    }

    manager.unlock_shared();

    d.invalidate_descriptors();

    if (!was_held)
        state.release_draw_data();
}

void OverlayRenderer::render(uint32_t target_width, uint32_t target_height, float viewport_x, float viewport_y, float viewport_w, float viewport_h) {
    Data &d = *data;
    if (!d.state || d.prepared_views.empty())
        return;

    DKState &state = *d.state;

    // scissors have to be inside the target
    const float x0 = std::clamp(viewport_x, 0.f, static_cast<float>(target_width));
    const float y0 = std::clamp(viewport_y, 0.f, static_cast<float>(target_height));
    const float x1 = std::clamp(viewport_x + viewport_w, 0.f, static_cast<float>(target_width));
    const float y1 = std::clamp(viewport_y + viewport_h, 0.f, static_cast<float>(target_height));
    if (!(viewport_w > 0.f) || !(viewport_h > 0.f) || x1 <= x0 || y1 <= y0) {
        d.prepared_views.clear();
        return;
    }

    const DkCmdBuf cmd = state.cmd;
    const bool was_held = state.draw_data_held;
    state.hold_draw_data();

    DkRasterizerState rasterizer;
    dkRasterizerStateDefaults(&rasterizer);
    rasterizer.cullMode = DkFace_None;
    rasterizer.frontFace = DkFrontFace_CW;
    dkCmdBufBindRasterizerState(cmd, &rasterizer);

    DkColorState color;
    dkColorStateDefaults(&color);
    dkColorStateSetBlendEnable(&color, 0, true);
    dkCmdBufBindColorState(cmd, &color);

    DkColorWriteState color_write;
    dkColorWriteStateDefaults(&color_write);
    dkCmdBufBindColorWriteState(cmd, &color_write);

    DkBlendState blend;
    dkBlendStateDefaults(&blend);
    dkBlendStateSetOps(&blend, DkBlendOp_Add, DkBlendOp_Add);
    dkBlendStateSetFactors(&blend, DkBlendFactor_SrcAlpha, DkBlendFactor_InvSrcAlpha, DkBlendFactor_Zero, DkBlendFactor_One);
    dkCmdBufBindBlendStates(cmd, 0, &blend, 1);
#ifndef __SWITCH2__
    {
        // deko3d writes the destination color factor where the destination alpha factor goes
        const uint32_t factor = blend.dstAlphaBlendFactor;
        const uint32_t words[2] = { METHOD_BLEND_ALPHA_DST, (factor & 0x1Fu) | ((factor & 0x20u) ? 0xC000u : 0u) };
        dkCmdBufReplayCmds(cmd, words, 2);
    }
#endif

    DkDepthStencilState depth_stencil;
    dkDepthStencilStateDefaults(&depth_stencil);
    depth_stencil.depthTestEnable = false;
    depth_stencil.depthWriteEnable = false;
    depth_stencil.stencilTestEnable = false;
    dkCmdBufBindDepthStencilState(cmd, &depth_stencil);

    const DkVtxAttribState attrib{ 0, 0, 0, DkVtxAttribSize_4x32, DkVtxAttribType_Float, 0 };
    dkCmdBufBindVtxAttribState(cmd, &attrib, 1);
    const DkVtxBufferState buffer_state{ sizeof(overlay::vertex), 0 };
    dkCmdBufBindVtxBufferState(cmd, &buffer_state, 1);

    dkCmdBufSetLineWidth(cmd, 1.0f);

    const DkShader *shaders[2] = { &d.vertex_shader.handle, &d.fragment_shader.handle };
    dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, 2);
    // the vertex shader writes no clip distance
    const uint32_t clip_words[2] = { METHOD_USER_CLIP_ENABLE, 0 };
    dkCmdBufReplayCmds(cmd, clip_words, 2);

    // the shaders have Y pointing down
    const DkViewport viewport{ viewport_x, viewport_y, viewport_w, viewport_h, 0.0f, 1.0f };
    dkCmdBufSetViewports(cmd, 0, &viewport, 1);
    const DkViewportSwizzle swizzle{ DkSwizzle_PositiveX, DkSwizzle_NegativeY, DkSwizzle_PositiveZ, DkSwizzle_PositiveW };
    dkCmdBufSetViewportSwizzles(cmd, 0, &swizzle, 1);

    const DkScissor scissor{
        static_cast<uint32_t>(x0),
        static_cast<uint32_t>(y0),
        static_cast<uint32_t>(x1) - static_cast<uint32_t>(x0),
        static_cast<uint32_t>(y1) - static_cast<uint32_t>(y0),
    };
    dkCmdBufSetScissors(cmd, 0, &scissor, 1);

    DkResHandle bound_textures[2] = { 0, 0 };
    for (auto &prepared : d.prepared_views) {
        for (const auto &draw_cmd : prepared.compiled.draw_commands) {
            d.draw_command(draw_cmd, viewport_w, viewport_h, viewport_x, viewport_y, bound_textures);
        }

        const auto timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                      .count();
        prepared.view->update(static_cast<uint64_t>(timestamp_us));
    }

    d.prepared_views.clear();

    if (!was_held)
        state.release_draw_data();
    state.queue_state_generation++;
}

} // namespace renderer::deko3d
