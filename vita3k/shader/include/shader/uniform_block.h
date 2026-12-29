#pragma once

#include <cstdint>
#include <gxm/types.h>
#include <util/align.h>

#include <array>
#include <cstring>
#include <utility>

namespace shader {

struct RenderVertUniformBlock {
    // What the position of a vertex is multiplied by for the host, with a viewport: x and y shrink to the viewport of
    // the host, which is larger by the guard band of a PS Vita (renderer::get_host_guard_band), x is mirrored for a
    // viewport of a negative width, and on OpenGL y also takes the flip. Without a viewport, the flip of OpenGL only.
    std::array<float, 4> viewport_flip;
    float viewport_flag;
    float screen_width;
    float screen_height;
    float z_offset;
    float z_scale;
    // host pixels for each guest pixel
    float point_scale;
    // 1 when fragments beyond the far plane must be clipped (see scene.cpp).
    float far_clip = 0.0f;
    float unclamped_depth = 0.0f;
    // The x and y of the viewport of the Vita (a negative scale mirrors), in the units of screen_width, where a Vita
    // snaps vertices
    float viewport_x_offset = 0.0f;
    float viewport_y_offset = 0.0f;
    float viewport_x_scale = 1.0f;
    float viewport_y_scale = 1.0f;
    // How many units of screen_width a pixel takes: 2 with MSAA and no downscale, where the surface is twice as large
    float units_per_pixel = 1.0f;
    // Not 0 when triangles are drawn as the points of their corners (SCE_GXM_POLYGON_MODE_TRIANGLE_POINT): the side of
    // the square a Vita draws for each corner, which is the width of the points and lines, in pixels of the host
    float corner_size = 0.0f;
};

// used internally to identify the field by the shader recompiler
// it is put next to the RenderVertUniformBlock so we don't forget to update both fields every time
enum VertUniformFieldId : uint32_t {
    VERT_UNIFORM_viewport_flip,
    VERT_UNIFORM_viewport_flag,
    VERT_UNIFORM_screen_width,
    VERT_UNIFORM_screen_height,
    VERT_UNIFORM_z_offset,
    VERT_UNIFORM_z_scale,
    VERT_UNIFORM_point_scale,
    VERT_UNIFORM_far_clip,
    VERT_UNIFORM_unclamped_depth,
    VERT_UNIFORM_viewport_x_offset,
    VERT_UNIFORM_viewport_y_offset,
    VERT_UNIFORM_viewport_x_scale,
    VERT_UNIFORM_viewport_y_scale,
    VERT_UNIFORM_units_per_pixel,
    VERT_UNIFORM_corner_size
};

struct alignas(16) RenderFragUniformBlock {
    float back_disabled = 0.0f;
    float front_disabled = 0.0f;
    float writing_mask = 0.0f;
    float use_raw_image = 0.0f;
    float res_multiplier = 1.0f;
    // Cast texture units and selected words, stored as float-valued bit masks.
    float cast_sampler_mask = 0.0f;
    float cast_phase_mask = 0.0f;
    float inv_frag_width = 1.0f;
    float inv_frag_height = 1.0f;
    // Cast scale excludes the render target's MSAA and downscale adjustments.
    float surface_res_multiplier = 1.0f;
    float raw_cast_mask = 0.0f;
    float iterator_written_mask = 16777215.0f;
    float is_srgb = 0.0f;
    float surface_lod = 0.0f;
    uint32_t surface_mask = 0;
    std::array<float, 1> padding{};
};

enum FragUniformFieldId : uint32_t {
    FRAG_UNIFORM_back_disabled,
    FRAG_UNIFORM_front_disabled,
    FRAG_UNIFORM_writing_mask,
    FRAG_UNIFORM_use_raw_image,
    FRAG_UNIFORM_res_multiplier,
    FRAG_UNIFORM_cast_sampler_mask,
    FRAG_UNIFORM_cast_phase_mask,
    FRAG_UNIFORM_inv_frag_width,
    FRAG_UNIFORM_inv_frag_height,
    FRAG_UNIFORM_surface_res_multiplier,
    FRAG_UNIFORM_raw_cast_mask,
    FRAG_UNIFORM_iterator_written_mask,
    FRAG_UNIFORM_is_srgb,
    FRAG_UNIFORM_surface_lod,
    FRAG_UNIFORM_surface_mask
};

template <typename T>
struct UniformBlockExtended {
    T base_block;

    uint64_t buffer_addresses[SCE_GXM_REAL_MAX_UNIFORM_BUFFER] = {};
    std::pair<int32_t, int32_t> buffer_bounds[SCE_GXM_REAL_MAX_UNIFORM_BUFFER] = {};
    std::pair<float, float> viewport_ratio[SCE_GXM_MAX_TEXTURE_UNITS] = {};
    std::pair<float, float> viewport_offset[SCE_GXM_MAX_TEXTURE_UNITS] = {};
    bool changed = false;
    uint16_t buffer_count = 0;
    uint16_t texture_count = 0;

    void set_buffer_count(uint16_t new_buffer_count) {
        if (new_buffer_count == buffer_count)
            return;

        changed = true;
        buffer_count = new_buffer_count;
    }

    void set_texture_count(uint16_t new_texture_count) {
        if (new_texture_count == texture_count)
            return;

        changed = true;
        texture_count = new_texture_count;
    }

    void set_buffer_address(int idx, uint64_t buffer_address) {
        if (buffer_addresses[idx] != buffer_address) {
            changed = true;
            buffer_addresses[idx] = buffer_address;
        }
    }

    void set_buffer_bounds(int idx, const std::pair<int32_t, int32_t> &bounds) {
        if (buffer_bounds[idx] != bounds) {
            changed = true;
            buffer_bounds[idx] = bounds;
        }
    }

    // with std140, the texture viewport fields take 16 bytes each
    static constexpr uint32_t get_buffer_addresses_offset(uint16_t buffer_count, uint16_t texture_count, bool std140 = false) {
        return align(sizeof(T), 8);
    }

    static constexpr uint32_t get_buffer_bounds_offset(uint16_t buffer_count, uint16_t texture_count, bool std140 = false) {
        return get_buffer_addresses_offset(buffer_count, texture_count) + buffer_count * sizeof(uint64_t);
    }

    // textures that are a part of a surface
    uint16_t viewport_bits = 0;

    void update_viewport_bit(int idx) {
        const uint16_t bit = static_cast<uint16_t>(1u << idx);
        const bool whole = viewport_ratio[idx] == std::pair(1.0f, 1.0f) && viewport_offset[idx] == std::pair(0.0f, 0.0f);
        viewport_bits = whole ? static_cast<uint16_t>(viewport_bits & ~bit) : static_cast<uint16_t>(viewport_bits | bit);
    }

    void set_viewport_ratio(int idx, const std::pair<float, float> &ratio) {
        if (viewport_ratio[idx] != ratio) {
            changed = true;
            viewport_ratio[idx] = ratio;
            update_viewport_bit(idx);
        }
    }

    static constexpr uint32_t get_viewport_ratio_offset(uint16_t buffer_count, uint16_t texture_count, bool std140 = false) {
        const uint32_t offset = get_buffer_bounds_offset(buffer_count, texture_count) + buffer_count * sizeof(buffer_bounds[0]);
        return std140 ? align(offset, 16) : offset;
    }

    uint16_t cast_sampler_bits = 0;
    uint16_t cast_phase_bits = 0;
    uint16_t raw_cast_bits = 0;

    void set_raw_cast_bit(int idx, bool is_raw) {
        const uint16_t bit = static_cast<uint16_t>(1u << idx);
        const uint16_t new_bits = is_raw ? static_cast<uint16_t>(raw_cast_bits | bit) : static_cast<uint16_t>(raw_cast_bits & ~bit);
        if (new_bits != raw_cast_bits) {
            changed = true;
            raw_cast_bits = new_bits;
        }
    }

    void set_cast_sampler_bit(int idx, bool is_cast, bool phase_hi, bool phase_view = false) {
        const uint16_t bit = static_cast<uint16_t>(1u << idx);
        const uint16_t new_bits = is_cast ? static_cast<uint16_t>(cast_sampler_bits | bit) : static_cast<uint16_t>(cast_sampler_bits & ~bit);
        const uint16_t new_phase = ((is_cast && phase_hi) || phase_view) ? static_cast<uint16_t>(cast_phase_bits | bit) : static_cast<uint16_t>(cast_phase_bits & ~bit);
        if (new_bits != cast_sampler_bits || new_phase != cast_phase_bits) {
            changed = true;
            cast_sampler_bits = new_bits;
            cast_phase_bits = new_phase;
        }
    }

    void set_viewport_offset(int idx, const std::pair<float, float> &offset) {
        if (viewport_offset[idx] != offset) {
            changed = true;
            viewport_offset[idx] = offset;
            update_viewport_bit(idx);
        }
    }

    static constexpr uint32_t get_viewport_offset_offset(uint16_t buffer_count, uint16_t texture_count, bool std140 = false) {
        return get_viewport_ratio_offset(buffer_count, texture_count, std140) + texture_count * (std140 ? 16 : sizeof(std::pair<float, float>));
    }

    static constexpr uint32_t get_size(const uint16_t buffer_count, const uint16_t texture_count, bool std140 = false) {
        if (std140)
            return get_viewport_offset_offset(buffer_count, texture_count, true) + texture_count * 16;
        uint32_t size = align(sizeof(T), 8);
        size += buffer_count * sizeof(uint64_t);
        size += buffer_count * sizeof(buffer_bounds[0]);
        size += texture_count * 4 * sizeof(uint32_t);
        return size;
    }

    // std140 layout, without buffer addresses
    uint32_t copy_to_std140(uint8_t *buffer) {
        const uint32_t size = get_size(0, texture_count, true);
        memset(buffer, 0, size);
        memcpy(buffer, &base_block, sizeof(T));
        uint8_t *const ratios = buffer + get_viewport_ratio_offset(0, texture_count, true);
        uint8_t *const offsets = buffer + get_viewport_offset_offset(0, texture_count, true);
        for (uint16_t i = 0; i < texture_count; i++) {
            memcpy(ratios + i * 16, &viewport_ratio[i], sizeof(viewport_ratio[i]));
            memcpy(offsets + i * 16, &viewport_offset[i], sizeof(viewport_offset[i]));
        }
        changed = false;
        return size;
    }

    uint32_t get_size() {
        return get_size(buffer_count, texture_count);
    }

    static constexpr uint32_t get_max_size() {
        return get_size(SCE_GXM_REAL_MAX_UNIFORM_BUFFER, SCE_GXM_MAX_TEXTURE_UNITS);
    }

    void copy_to(uint8_t *buffer) {
        memcpy(buffer, &base_block, sizeof(T));
        buffer += align(sizeof(T), 8);

        // buffer addresses
        memcpy(buffer, buffer_addresses, buffer_count * sizeof(uint64_t));
        buffer += buffer_count * sizeof(uint64_t);

        memcpy(buffer, buffer_bounds, buffer_count * sizeof(buffer_bounds[0]));
        buffer += buffer_count * sizeof(buffer_bounds[0]);

        // texture viewport fields
        memcpy(buffer, viewport_ratio, texture_count * sizeof(viewport_ratio[0]));
        buffer += texture_count * sizeof(viewport_ratio[0]);
        memcpy(buffer, viewport_offset, texture_count * sizeof(viewport_offset[0]));

        changed = false;
    }
};

using RenderVertUniformBlockExtended = UniformBlockExtended<RenderVertUniformBlock>;
using RenderFragUniformBlockExtended = UniformBlockExtended<RenderFragUniformBlock>;

} // namespace shader
