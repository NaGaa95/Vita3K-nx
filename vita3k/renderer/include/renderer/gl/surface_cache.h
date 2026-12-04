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

#pragma once

#include <glutil/object_array.h>
#include <gxm/types.h>
#include <mem/ptr.h>
#include <renderer/gxm_types.h>

#include <array>
#include <memory>
#include <unordered_map>
#include <vector>

#include <glad/glad.h>

struct MemState;

namespace renderer {
struct State;

namespace gl {

struct GLRenderTarget;

enum SurfaceTextureRetrievePurpose {
    READING,
    WRITING,
    SAMPLING,
};

struct GLSurfaceCacheInfo {
    enum {
        FLAG_DIRTY = 1 << 0,
        FLAG_FREE = 1 << 1
    };

    std::uint32_t flags = FLAG_FREE;
};

struct GLCastedTexture {
    GLObjectArray<1> texture;
    std::uint64_t last_used_time = 0; // Use for garbage collect on the next frame
    std::uint32_t cropped_x = 0;
    std::uint32_t cropped_y = 0;
    std::uint32_t cropped_width = 0;
    std::uint32_t cropped_height = 0;
    SceGxmColorBaseFormat format;
    bool is_srgb = false;
};

struct GLColorSurfaceCacheInfo : public GLSurfaceCacheInfo {
    std::uint16_t width;
    std::uint16_t height;
    uint16_t original_width;
    uint16_t original_height;
    std::uint32_t pixel_stride;
    std::size_t total_bytes;

    SceGxmColorBaseFormat format;
    std::uint32_t swizzle;

    Ptr<void> data;
    bool is_ping_pong_dirty;
    bool is_ping_pong_mipmapped = false;
    bool is_mipmap_dirty = true;
    GLObjectArray<1> gl_texture;
    GLObjectArray<1> raw_texture;
    bool raw_filled = false;
    bool raw_blended = false;
    GLObjectArray<1> gl_srgb_texture;
    GLObjectArray<1> gl_ping_pong_texture;
    // what the surface had at the start of the scene, read in its place while it is rendered to
    GLObjectArray<1> scene_start_texture;

    std::vector<std::unique_ptr<GLCastedTexture>> casted_textures;
    // The texture this surface last gave up. A game that alternates two formats at one address
    // every frame swaps between the two instead of allocating and freeing every time.
    GLObjectArray<1> alternate_texture;
    GLObjectArray<1> alternate_srgb_texture;
    GLenum alternate_internal_format = 0;
    std::uint16_t alternate_width = 0;
    std::uint16_t alternate_height = 0;
};

struct GLDepthStencilSurfaceCacheInfo : public GLSurfaceCacheInfo {
    SceGxmDepthStencilSurface surface;
    GLObjectArray<1> gl_texture;
    GLObjectArray<1> gl_read_texture;
    std::int32_t width;
    std::int32_t height;
    std::int32_t read_width = 0;
    std::int32_t read_height = 0;
    // multisample mode of the render target that last wrote it
    SceGxmMultisampleMode multisample_mode = SCE_GXM_MULTISAMPLE_NONE;
    // copy with one texel per sample, given to textures reading a multisampled depth
    GLObjectArray<1> sample_texture;
    std::int32_t sample_texture_width = 0;
    std::int32_t sample_texture_height = 0;
};

void generate_surface_mipmaps(GLuint texture, float res_multiplier);

class GLSurfaceCache {
private:
    static constexpr std::uint32_t MAX_CACHE_SIZE_PER_CONTAINER = 64;

    std::map<std::uint64_t, std::unique_ptr<GLColorSurfaceCacheInfo>, std::greater<std::uint64_t>> color_surface_textures;
    std::array<GLDepthStencilSurfaceCacheInfo, MAX_CACHE_SIZE_PER_CONTAINER> depth_stencil_textures;
    std::unordered_map<std::uint64_t, GLObjectArray<1>> framebuffer_array;

    std::vector<size_t> last_use_color_surface_index;
    std::vector<size_t> last_use_depth_stencil_surface_index;

    GLObjectArray<1> typeless_copy_buffer;
    std::size_t typeless_copy_buffer_size = 0;

    // read and draw framebuffers used to scale multisampled depth surfaces
    GLObjectArray<2> depth_scale_framebuffers;

    const GLRenderTarget *target = nullptr;
    std::uint64_t scene_color_address = 0;
    // the color surface being rendered to: its mips stay dirty while it is sampled during its scene
    std::uint64_t written_color_address = 0;

private:
    void attach_raw_texture(GLuint framebuffer, Address address);
    bool allocate_color_texture(GLColorSurfaceCacheInfo &info, GLenum internal_format, GLenum upload_format, GLenum data_type);
    void replace_color_texture(const State &state, GLuint old_texture, const GLColorSurfaceCacheInfo &info);

    void do_typeless_copy(const GLuint dest_texture, const GLuint source_texture, const GLenum dest_internal,
        const GLenum dest_upload_format, const GLenum dest_type, const int dest_bpp, const GLenum source_format, const GLenum source_type,
        const int source_bpp, const int dest_x, const int y, const int source_texture_width, const int dest_width, const int height);
    void save_scene_start(GLColorSurfaceCacheInfo &info);
    GLuint retrieve_depth_samples(GLDepthStencilSurfaceCacheInfo &info, std::int32_t width, std::int32_t height);

public:
    // GL_EXT_texture_sRGB_decode, only used by the screen renderer: an RGBA8 surface written with gamma
    // is rendered through an sRGB view of it, so the surface textures themselves are never sRGB
    bool support_srgb_decode = false;

    explicit GLSurfaceCache();

    void cleanup();
    GLuint raw_texture_for_surface(Address address, bool require_valid = true) const;
    void mark_raw_surface_draw(Address address, bool blended);

    GLuint retrieve_color_surface_texture_handle(const State &state, std::uint16_t width, std::uint16_t height, const std::uint32_t pixel_stride,
        const SceGxmColorBaseFormat color_format, Ptr<void> address, SurfaceTextureRetrievePurpose purpose, std::uint32_t &swizzle,
        std::uint16_t *stored_height = nullptr, std::uint16_t *stored_width = nullptr, bool is_srgb = false);
    GLuint retrieve_ping_pong_color_surface_texture_handle(Ptr<void> address, float mipmap_res_multiplier);

    GLuint retrieve_depth_stencil_texture_handle(const State &state, const MemState &mem, const SceGxmDepthStencilSurface &surface, std::int32_t force_width = -1,
        std::int32_t force_height = -1, const bool is_reading = false);
    GLuint retrieve_framebuffer_handle(const State &state, const MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
        GLuint *color_texture_handle = nullptr, GLuint *ds_texture_handle = nullptr,
        std::uint16_t *stored_height = nullptr);

    void set_render_target(const GLRenderTarget *new_target) {
        target = new_target;
    }
    void begin_scene(Ptr<void> color_address);
    void end_scene() {
        scene_color_address = 0;
    }

    GLuint sourcing_color_surface_for_presentation(Ptr<const void> address, uint32_t width, uint32_t height, const std::uint32_t pitch, float *uvs, const float res_multiplier, SceFVector2 &texture_size, SceGxmColorFormat &color_format);
    std::vector<uint32_t> dump_frame(Ptr<const void> address, uint32_t width, uint32_t height, uint32_t pitch, float res_multiplier, bool support_get_texture_sub_image);
};
} // namespace gl
} // namespace renderer
