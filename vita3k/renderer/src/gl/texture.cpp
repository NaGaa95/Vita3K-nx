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

#include <cstring>
#include <memory>

#include <renderer/functions.h>
#include <renderer/profile.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/types.h>

#include <gxm/functions.h>

namespace renderer::gl {

using namespace texture;

static void apply_sampler_state(const SceGxmTexture &gxm_texture, const GLenum texture_bind_type, const int anisotropic_filtering, const bool has_mipmaps) {
    const SceGxmTextureAddrMode uaddr = (SceGxmTextureAddrMode)(gxm_texture.uaddr_mode);
    const SceGxmTextureAddrMode vaddr = (SceGxmTextureAddrMode)(gxm_texture.vaddr_mode);

    const GLenum mag_filter = translate_minmag_filter((SceGxmTextureFilter)gxm_texture.mag_filter);
    // linear strided textures use the mag filter as the min filter too
    const GLenum min_filter = gxm_texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED
        ? mag_filter : translate_minmag_filter((SceGxmTextureFilter)gxm_texture.min_filter);

    glTexParameteri(texture_bind_type, GL_TEXTURE_WRAP_S, translate_wrap_mode(uaddr));
    glTexParameteri(texture_bind_type, GL_TEXTURE_WRAP_T, translate_wrap_mode(vaddr));
#ifndef __ANDROID__
    glTexParameterf(texture_bind_type, GL_TEXTURE_LOD_BIAS, (static_cast<float>(gxm_texture.lod_bias) - 31.f) / 8.f);
#endif
    glTexParameteri(texture_bind_type, GL_TEXTURE_MIN_LOD, gxm_texture.true_lod_min());
    // select the mips as Vulkan does: a streamed texture keeps its minimum LOD above the mips it has not loaded yet
    GLenum mip_min_filter = min_filter;
    if (has_mipmaps) {
        if (min_filter == GL_NEAREST)
            mip_min_filter = gxm_texture.mip_filter ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST;
        else
            mip_min_filter = gxm_texture.mip_filter ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST;
    }
    glTexParameteri(texture_bind_type, GL_TEXTURE_MIN_FILTER, mip_min_filter);
    glTexParameteri(texture_bind_type, GL_TEXTURE_MAG_FILTER, mag_filter);

    // anisotropic filtering
    // textures that are point-sampled or have no mipmaps (lookup tables...) can contain data other than color
    const bool use_anisotropy = anisotropic_filtering > 1 && (min_filter != GL_NEAREST || mag_filter != GL_NEAREST) && has_mipmaps;
    // we don't need to check for the existence of this extension because it is considered an ubiquitous extension
    glTexParameterf(texture_bind_type, GL_TEXTURE_MAX_ANISOTROPY_EXT, use_anisotropy ? static_cast<float>(anisotropic_filtering) : 1.f);
}

bool GLTextureCache::init(const bool hashless_texture_cache, const fs::path &texture_folder, const std::string_view game_id) {
    TextureCache::init(hashless_texture_cache, texture_folder, game_id);
    backend = Backend::OpenGL;

    // check for dxt support
    int total_extensions = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &total_extensions);
    for (int i = 0; i < total_extensions; i++) {
        auto ext_name = reinterpret_cast<const char *>(glGetStringi(GL_EXTENSIONS, i));
        if (strcmp(ext_name, "GL_EXT_texture_compression_s3tc") == 0) {
            support_dxt = true;
        }

        if (strcmp(ext_name, "GL_KHR_texture_compression_astc_ldr") == 0) {
            support_astc = true;
        }

        // ETC1 stays on the CPU decoder (support_etc false): the Vita stores each block as two
        // little-endian words, not in the byte order an ETC2 upload expects.
    }

    for (int i = 0; i < total_extensions; i++) {
        const auto ext_name = reinterpret_cast<const char *>(glGetStringi(GL_EXTENSIONS, i));
        if (strcmp(ext_name, "GL_EXT_texture_sRGB_R8") == 0)
            support_srgb_r8 = true;
        else if (strcmp(ext_name, "GL_EXT_texture_sRGB_RG8") == 0)
            support_srgb_rg8 = true;
    }

    return textures.init(glGenTextures, glDeleteTextures);
}

void GLTextureCache::cleanup() {
    textures.cleanup();
    targets.fill(0);
    internal_formats.fill(0);
    texture_lookup.clear();
    texture_queue.items.clear();
    texture_queue.head = nullptr;
    sampler_lookup.clear();
    sampler_queue.items.clear();
    sampler_queue.head = nullptr;
    available_textures_hash.clear();
    exported_textures_hash.clear();
    current_info = nullptr;
    exporting_texture = false;
    importing_texture = false;
    imported_texture_raw_data.clear();
    imported_texture_decoded = nullptr;
    free_dds_descriptor();
}

void GLTextureCache::select(size_t index, const SceGxmTexture &texture) {
    const GLenum target = get_gl_texture_type(texture);
    if (targets[index] != target) {
        // a texture name cannot be bound to another target than its first one
        if (targets[index] != 0)
            textures.recreate(index, glGenTextures);
        targets[index] = target;
    }
    glBindTexture(target, textures[index]);
    current_index = index;
}

// from EXT_texture_sRGB, EXT_texture_sRGB_R8 and EXT_texture_sRGB_RG8
#ifndef GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT 0x8C4D
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT 0x8C4E
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT 0x8C4F
#endif
#ifndef GL_SR8_EXT
#define GL_SR8_EXT 0x8FBD
#define GL_SRG8_EXT 0x8FBE
#endif

GLenum GLTextureCache::linear_to_srgb(const GLenum format) const {
    switch (format) {
    case GL_R8:
        if (support_srgb_r8)
            return GL_SR8_EXT;
        break;
    case GL_RG8:
        if (support_srgb_rg8)
            return GL_SRG8_EXT;
        break;
    case GL_RGBA:
    case GL_RGBA8:
        return GL_SRGB8_ALPHA8;
    case GL_RGB8:
        return GL_SRGB8;
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
        return GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT;
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
        return GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT;
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
        return GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT;
    case GL_COMPRESSED_RGBA_BPTC_UNORM:
        return GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM;
    case GL_COMPRESSED_RGB8_ETC2:
        return GL_COMPRESSED_SRGB8_ETC2;
#define ASTC_FMT(b_x, b_y)                      \
    case GL_COMPRESSED_RGBA_ASTC_##b_x##x##b_y: \
        return GL_COMPRESSED_SRGB8_ALPHA8_ASTC_##b_x##x##b_y;

#include "../texture/astc_formats.inc"
#undef ASTC_FMT
    default:
        break;
    }
    LOG_WARN_ONCE("Trying to use gamma correction with non-compatible format {}", log_hex(format));
    return format;
}

static GLenum bcn_to_rgba8(const SceGxmTextureBaseFormat format) {
    switch (format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
        return GL_R8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC4:
        return GL_R8_SNORM;
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
        return GL_RG8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_SBC5:
        return GL_RG8_SNORM;
    default:
        // BC1/2/3
        return GL_RGBA8;
    }
}

void GLTextureCache::configure_texture(const SceGxmTexture &gxm_texture) {
    R_PROFILE(__func__);

    const SceGxmTextureFormat fmt = renderer::texture::get_upload_format(gxm::get_format(gxm_texture));
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(fmt);
    uint32_t width = gxm::get_width(gxm_texture);
    uint32_t height = gxm::get_height(gxm_texture);
    const GLint *const swizzle = translate_swizzle(fmt);
    uint32_t mip_count = renderer::texture::get_upload_mip(gxm_texture.true_mip_count(), width, height);

    const GLenum texture_bind_type = get_gl_texture_type(gxm_texture);

    if (mip_count)
        glTexParameteri(texture_bind_type, GL_TEXTURE_MAX_LEVEL, mip_count - 1);

#ifdef __ANDROID__
    for (int i = 0; i < 4; i++) {
        glTexParameteri(texture_bind_type, GL_TEXTURE_SWIZZLE_R + i, swizzle[i]);
    }
#else
    glTexParameteriv(texture_bind_type, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
#endif

    apply_sampler_state(gxm_texture, texture_bind_type, anisotropic_filtering, mip_count > 1);

    const auto texture_type = gxm_texture.texture_type();
    const auto base_fmt = gxm::get_base_format(fmt);

    std::uint32_t org_width = width;
    std::uint32_t org_height = height;

    uint32_t mip_index = 0;

    const bool is_etc = gxm::is_etc_format(base_fmt);
    // hardware compressed upload
    const bool use_compressed_api = (gxm::is_bcn_format(base_fmt) && support_dxt) || (is_etc && support_etc);

    GLenum internal_format = translate_internal_format(base_format);
    GLenum format = translate_format(base_format);
    GLenum type = use_compressed_api ? 0 : GL_UNSIGNED_BYTE;

    if (is_etc ? !support_etc : (!support_dxt && gxm::is_block_compressed_format(base_format))) {
        // texture is decompressed on the CPU
        internal_format = bcn_to_rgba8(base_format);
        int num_comp = is_etc ? 4 : gxm::get_num_components(base_format);
        format = (num_comp == 4) ? GL_RGBA : (num_comp == 2 ? GL_RG : GL_RED);
    } else if (!use_compressed_api) {
        type = translate_type(base_format);
    }
    if (gxm_texture.gamma_mode)
        internal_format = linear_to_srgb(internal_format);
    internal_formats[current_index] = internal_format;

    // GXM's cube map index is same as OpenGL: right, left, top, bottom, front, back
    GLenum upload_type = GL_TEXTURE_2D;

    std::uint32_t face_total_count = 1;
    std::uint32_t face_iterated = 0;

    if ((texture_type == SCE_GXM_TEXTURE_CUBE) || (texture_type == SCE_GXM_TEXTURE_CUBE_ARBITRARY)) {
        upload_type = GL_TEXTURE_CUBE_MAP_POSITIVE_X;
        face_total_count = 6;
    }

    while (face_iterated < face_total_count && width && height) {
        if (use_compressed_api) {
            size_t compressed_size = renderer::texture::get_compressed_size(base_fmt, width, height);
            glCompressedTexImage2D(upload_type, mip_index, internal_format, width, height, 0, static_cast<GLsizei>(compressed_size), nullptr);
        } else {
            glTexImage2D(upload_type, mip_index, internal_format, width, height, 0, format, type, nullptr);
        }

        mip_index++;
        width /= 2;
        height /= 2;

        if (mip_index == mip_count) {
            mip_index = 0;
            face_iterated++;

            upload_type++;

            width = org_width;
            height = org_height;
        }
    }
}

void GLTextureCache::upload_texture_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, uint32_t mip_index, const void *pixels, int face, uint32_t pixels_per_stride) {
    R_PROFILE(__func__);
    // A client-memory upload makes glthread drain its queue and run the pending batch on this
    // thread. Copied into the unpack ring, the upload is just another queued command. The copy
    // covers exactly the rows GL will read: whole strides, and the last row only to its width.
    const auto stage = [&](std::size_t row_bytes, std::size_t stride_bytes, std::size_t rows) -> const void * {
        if (!unpack_ring_buffer)
            unpack_ring_buffer = std::make_unique<RingBuffer>(GL_PIXEL_UNPACK_BUFFER, std::size_t(64) * 1024 * 1024);
        const std::size_t size = rows ? (rows - 1) * stride_bytes + row_bytes : 0;
        const auto [destination, offset] = unpack_ring_buffer->allocate(size);
        if (!destination || !size) {
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            return pixels;
        }
        std::memcpy(destination, pixels, size);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpack_ring_buffer->handle());
        return reinterpret_cast<const void *>(static_cast<std::uintptr_t>(offset));
    };
    const auto unstage = [&]() {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        if (unpack_ring_buffer)
            unpack_ring_buffer->draw_call_done();
    };

    GLenum upload_type = GL_TEXTURE_2D;
    if (face > 0)
        // GXM's cube map index is same as OpenGL: right, left, top, bottom, front, back
        upload_type = GL_TEXTURE_CUBE_MAP_POSITIVE_X + (face - 1);

    if (gxm::is_bcn_format(base_format) || renderer::texture::is_astc_format(base_format) || gxm::is_etc_format(base_format)) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(pixels_per_stride));

        if (gxm::is_bcn_format(base_format) || gxm::is_etc_format(base_format)) {
            // ETC1 blocks are 8 bytes as well
            const GLint block_size = (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC4 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_SBC4 || gxm::is_etc_format(base_format))
                ? 8
                : 16;
            glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_SIZE, block_size);
            glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_WIDTH, 4);
            glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_HEIGHT, 4);
        } else {
            // ASTC
            const auto [block_width, block_height] = gxm::get_block_size(base_format);
            // all ASTC blocks are always 16 bytes
            glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_SIZE, 16);
            glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_WIDTH, block_width);
            glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_HEIGHT, block_height);
        }

        // the format of a compressed upload must be the internal format, which may be sRGB
        const GLenum format = internal_formats[current_index] ? internal_formats[current_index] : translate_format(base_format);
        size_t compressed_size = renderer::texture::get_compressed_size(base_format, width, height);
        // ETC1 is staged like the 8 byte BCn blocks
        const bool bcn = gxm::is_bcn_format(base_format) || gxm::is_etc_format(base_format);
        const auto [astc_width, astc_height] = gxm::get_block_size(base_format);
        const std::size_t block_width = bcn ? 4 : astc_width;
        const std::size_t block_height = bcn ? 4 : astc_height;
        const std::size_t block_bytes = bcn ? ((base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_UBC4 || base_format == SCE_GXM_TEXTURE_BASE_FORMAT_SBC4 || gxm::is_etc_format(base_format)) ? 8 : 16) : 16;
        const void *source = stage((width + block_width - 1) / block_width * block_bytes,
            (pixels_per_stride + block_width - 1) / block_width * block_bytes, (height + block_height - 1) / block_height);
        glCompressedTexSubImage2D(upload_type, mip_index, 0, 0, width, height, format, static_cast<GLsizei>(compressed_size), source);
        unstage();

        glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_SIZE, 0);
        glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_WIDTH, 0);
        glPixelStorei(GL_UNPACK_COMPRESSED_BLOCK_HEIGHT, 0);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    } else {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(pixels_per_stride));
        // rows are tightly packed, the default 4 byte alignment reads past rows of 1 or 2 byte texels
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        const GLenum format = translate_format(base_format);
        const GLenum type = translate_type(base_format);
        const std::size_t bits = gxm::bits_per_pixel(base_format);
        const void *source = stage((width * bits + 7) / 8, (pixels_per_stride * bits + 7) / 8, height);
        glTexSubImage2D(upload_type, mip_index, 0, 0, width, height, format, type, source);
        unstage();

        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }
}

void GLTextureCache::import_configure_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, bool is_srgb, uint16_t nb_components, uint16_t mipcount, bool swap_rb) {
    SceGxmTexture &gxm_texture = current_info->texture;
    GLint default_swizzle[] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
    const GLint *swizzle = default_swizzle;
    if (nb_components == 3)
        default_swizzle[3] = GL_ONE;
    else if (nb_components <= 2)
        swizzle = translate_swizzle(gxm::get_format(gxm_texture));

    if (swap_rb)
        std::swap(default_swizzle[0], default_swizzle[2]);

    const GLenum texture_bind_type = GL_TEXTURE_2D;

    glTexParameteri(texture_bind_type, GL_TEXTURE_MAX_LEVEL, mipcount - 1);
#ifdef __ANDROID__
    for (int i = 0; i < 4; i++) {
        glTexParameteri(texture_bind_type, GL_TEXTURE_SWIZZLE_R + i, swizzle[i]);
    }
#else
    glTexParameteriv(texture_bind_type, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
#endif

    apply_sampler_state(gxm_texture, texture_bind_type, anisotropic_filtering, mipcount > 1);

    bool compressed = gxm::is_bcn_format(base_format) || renderer::texture::is_astc_format(base_format);
    const GLenum internal_format = is_srgb ? linear_to_srgb(translate_internal_format(base_format)) : translate_internal_format(base_format);
    // the compressed uploads of an sRGB replacement must use its sRGB internal format
    internal_formats[current_index] = is_srgb ? internal_format : 0;
    const GLenum format = translate_format(base_format);
    const GLenum type = compressed ? 0 : translate_type(base_format);

    // GXM's cube map index is same as OpenGL: right, left, top, bottom, front, back
    GLenum upload_type = GL_TEXTURE_2D;

    const bool is_cube = current_info->texture.texture_type() == SCE_GXM_TEXTURE_CUBE || current_info->texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY;
    if (is_cube)
        upload_type = GL_TEXTURE_CUBE_MAP_POSITIVE_X;

    for (uint32_t face = 0; face < (is_cube ? 6U : 1U); face++) {
        uint32_t mip_width = width;
        uint32_t mip_height = height;
        for (uint32_t mip = 0; mip < mipcount; mip++) {
            if (compressed) {
                size_t compressed_size = renderer::texture::get_compressed_size(base_format, mip_width, mip_height);
                glCompressedTexImage2D(upload_type, mip, internal_format, mip_width, mip_height, 0, compressed_size, nullptr);
            } else {
                glTexImage2D(upload_type, mip, internal_format, mip_width, mip_height, 0, format, type, nullptr);
            }
            mip_width = std::max(mip_width / 2, 1U);
            mip_height = std::max(mip_height / 2, 1U);
        }

        upload_type++;
    }
}

namespace texture {

GLenum get_gl_texture_type(const SceGxmTexture &gxm_texture) {
    const std::uint32_t type = gxm_texture.texture_type();
    return ((type == SCE_GXM_TEXTURE_CUBE) || (type == SCE_GXM_TEXTURE_CUBE_ARBITRARY)) ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
}

void bind_texture_without_cache(GLTextureCache &cache, const SceGxmTexture &gxm_texture, MemState &mem) {
    R_PROFILE(__func__);
    cache.select(0, gxm_texture);
    cache.configure_texture(gxm_texture);
    cache.upload_texture(gxm_texture, mem);
}

} // namespace texture
} // namespace renderer::gl
