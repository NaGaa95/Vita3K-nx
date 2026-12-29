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

#include <renderer/functions.h>

#include <renderer/profile.h>
#include <renderer/surface_layout.h>
#include <renderer/surface_tracking.h>
#include <renderer/texture_cache.h>

#include <gxm/functions.h>
#include <mem/ptr.h>
#include <util/align.h>
#include <util/change_hash.h>
#include <util/log.h>
#ifdef __SWITCH__
#endif

#include <algorithm>
#include <cstring>
#include <numeric>
#include <span>
#if defined(__x86_64__) && !defined(__APPLE__)
#include <xxh_x86dispatch.h>
#else
#define XXH_INLINE_ALL
#include <xxhash.h>
#endif

namespace renderer {
namespace texture {

static uint64_t hash_data(const void *data, size_t size) {
    return XXH3_64bits(data, size);
}

static uint64_t hash_palette_data(const SceGxmTexture &texture, size_t count, const MemState &mem) {
    const uint32_t *const palette_bytes = get_texture_palette(texture, mem);
    return hash_data(palette_bytes, count * sizeof(uint32_t));
}

uint64_t hash_texture_data(const SceGxmTexture &texture, uint32_t texture_size, const MemState &mem) {
    const SceGxmTextureFormat format = gxm::get_format(texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    const Ptr<const void> data(texture.data_addr << 2);
    uint64_t data_hash = 0;

    // Queued binds may reference memory the guest has already unmapped.
    if (data.address() && !is_valid_addr_len(mem, data.address(), texture_size)) {
        LOG_WARN_ONCE("Texture data not in valid memory (addr=0x{:08X} size={}), not hashing", data.address(), texture_size);
        return 0;
    }

    if (data.address()) {
        data_hash = change_hash(data.get(mem), texture_size);
    }

    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        return data_hash ^ hash_palette_data(texture, 16, mem);
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
        return data_hash ^ hash_palette_data(texture, 256, mem);
    default:
        return data_hash;
    }
}

// Function to hash an arbitrary swizzled texture in the most optimized way possible
// this is a recursive function which calls itself on the 4 higher block making the sizzle
// once a block entirely in the swizzle is found, it stops and hash it
// the pixels should be hash in the exact order they appear in the memory
static void hash_arbitrary_swizzled(const uint8_t *data, uint32_t width, uint32_t height, uint32_t texture_width, uint32_t texture_height, uint32_t texture_size, XXH3_state_t *hash_state) {
    if (width >= texture_width && height >= texture_height) {
        // whole block is included, hash it
        XXH3_64bits_update(hash_state, data, texture_size);
        return;
    }

    // divide the current block in 4 subblocks
    const uint32_t block_width = texture_width / 2;
    const uint32_t block_height = texture_height / 2;
    const uint32_t block_size = texture_size / 4;

    // we always hash the first subblock (it always contains something)
    hash_arbitrary_swizzled(data, width, height, block_width, block_height, block_size, hash_state);

    if (height > block_height) {
        hash_arbitrary_swizzled(data + block_size, width, height - block_height, block_width, block_height, block_size, hash_state);
    }

    if (width > block_width) {
        hash_arbitrary_swizzled(data + 2 * block_size, width - block_width, height, block_width, block_height, block_size, hash_state);
    }

    if (height > block_height && width > block_width) {
        hash_arbitrary_swizzled(data + 3 * block_size, width - block_width, height - block_height, block_width, block_height, block_size, hash_state);
    }
}

// hash only the visible pixels of a tiled texture
static void hash_unaligned_tiled(const uint8_t *data, uint32_t width, uint32_t height, uint32_t block_width, uint32_t block_height, uint32_t bpp, XXH3_state_t *hash_state) {
    // a tile is 32x32
    constexpr uint32_t tile_mask = 0x1F;

    const uint32_t width_down_aligned = align_down(width, 32);
    const uint32_t height_down_aligned = align_down(height, 32);

    // we need to take blocks into account, so consider a block line as
    // a 32xblock_height rectangle of pixels
    const uint32_t tile_block_lines = 32 / block_height;
    const uint32_t total_line_size = (32 * block_height * bpp) / 8;

    if (width == width_down_aligned) {
        // just hash everything (except the bottom) in one go
        const uint32_t hash_size = (width * height_down_aligned * bpp) / 8;
        XXH3_64bits_update(hash_state, data, hash_size);
        data += hash_size;
    } else {
        // need to hash block lines one by one
        const uint32_t block_lines = height_down_aligned / 32;
        const uint32_t filled_line_size = (width_down_aligned * 32 * bpp) / 8;
        const uint32_t end_line_used = ((width & tile_mask) * block_height * bpp) / 8;

        // we are only using the left of the tiles
        for (uint32_t block_line = 0; block_line < block_lines; block_line++) {
            XXH3_64bits_update(hash_state, data, filled_line_size);
            data += filled_line_size;

            for (uint32_t tile_block_line = 0; tile_block_line < tile_block_lines; tile_block_line++) {
                XXH3_64bits_update(hash_state, data, end_line_used);
                data += total_line_size;
            }
        }
    }

    if (height == height_down_aligned)
        // we are done
        return;

    // we are only using the top of the tiles
    const uint32_t tile_size = (32 * 32 * bpp) / 8;
    const uint32_t used_tile_size = (32 * (height & tile_mask) * bpp) / 8;
    const uint32_t nb_tiles_x = width_down_aligned / 32;
    for (uint32_t tile_x = 0; tile_x < nb_tiles_x; tile_x++) {
        XXH3_64bits_update(hash_state, data, used_tile_size);
        data += tile_size;
    }

    if (width == width_down_aligned)
        // we are done
        return;

    // We are only using the top left part of the bottom right tile
    const uint32_t end_line_used = ((width & tile_mask) * block_height * bpp) / 8;
    const uint32_t nb_lines_used = (height & tile_mask) / block_height;
    for (uint32_t line = 0; line < nb_lines_used; line++) {
        XXH3_64bits_update(hash_state, data, end_line_used);
        data += total_line_size;
    }
}

uint64_t hash_texture_nostride(const SceGxmTexture &texture, const MemState &mem) {
    const SceGxmTextureFormat format = gxm::get_format(texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(format);
    const Ptr<const uint8_t> data(texture.data_addr << 2);

    if (!data)
        return 0;

    uint32_t width = gxm::get_width(texture);
    uint32_t height = gxm::get_height(texture);
    auto [block_width, block_height] = gxm::get_block_size(base_format);
    width = align(width, block_width);
    height = align(height, block_height);

    // put the width and height of the texture in the hash
    // also put the gamma mode in case the same texture is used with and without srgb
    // and put the swizzle, although it's only used for textures with 3 or more components
    uint64_t hash = width << 16
        | height
        | static_cast<uint64_t>(texture.gamma_mode != 0) << 32
        | static_cast<uint64_t>(texture.swizzle_format) << 33;

    // handle paletted texture (create one hash for each variant)
    switch (base_format) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        hash ^= hash_palette_data(texture, 16, mem);
        // update the block dimensions in this case (needed for hashing latter)
        block_width = 2;
        block_height = 1;
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
        hash ^= hash_palette_data(texture, 256, mem);
        break;
    default:
        break;
    }

    // special case
    if (gxm::is_yuv_format(base_format)) {
        hash ^= hash_data(data.get(mem), gxm::texture_size_first_mip(texture));
        return hash;
    }

    const uint32_t bpp = gxm::bits_per_pixel(base_format);

    // if there is no pixel in the stride, we can just hash the whole texture
    bool has_no_stride = true;
    uint32_t stride_in_pixels = width;
    switch (texture.texture_type()) {
    case SCE_GXM_TEXTURE_LINEAR_STRIDED:
        stride_in_pixels = (gxm::get_stride_in_bytes(texture) * 8) / bpp;
        has_no_stride = stride_in_pixels == width;
        break;
    case SCE_GXM_TEXTURE_LINEAR:
        stride_in_pixels = align(width, 8);
        has_no_stride = stride_in_pixels == width;
        break;
    case SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY:
    case SCE_GXM_TEXTURE_CUBE_ARBITRARY:
        // it has no stride if both width and height are powers of 2
        has_no_stride = (width & (width - 1)) == 0 && (height & (height - 1)) == 0;
        break;
    case SCE_GXM_TEXTURE_TILED:
        // it has no stride if both the width and height are multiple of the tile size (32)
        stride_in_pixels = align(width, 32);
        has_no_stride = (width & 0x1F) == 0 && (height & 0x1F) == 0;
        break;
    default:
        break;
    }

    if (has_no_stride) {
        // just hash the whole first mips and we are done
        // perform the computation with 64-bit integers for safety
        // I checked, width * height * bpp will always fit in a 32-bit unsigned integer
        uint32_t texture_size = (width * height * bpp) / 8;
        hash ^= hash_data(data.get(mem), texture_size);
        return hash;
    }

    // all the pixels are not in a contiguous memory range
    static XXH3_state_t *hash_state = XXH3_createState();
    XXH3_64bits_reset(hash_state);

    if (texture.texture_type() == SCE_GXM_TEXTURE_LINEAR || texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        // hash line by line
        // need to take block compressed textures into account
        uint32_t block_stride_in_bytes = (stride_in_pixels * block_height * bpp) / 8;
        uint32_t block_width_in_bytes = (width * block_height * bpp) / 8;
        uint32_t nb_blocks_y = height / block_height;
        const uint8_t *data_loc = data.get(mem);
        for (uint32_t block_y = 0; block_y < nb_blocks_y; block_y++) {
            XXH3_64bits_update(hash_state, data_loc, block_width_in_bytes);
            data_loc += block_stride_in_bytes;
        }

        hash ^= XXH3_64bits_digest(hash_state);
        return hash;
    }

    if (texture.texture_type() == SCE_GXM_TEXTURE_TILED) {
        // some side tiles have non-used pixels
        hash_unaligned_tiled(data.get(mem), width, height, block_width, block_height, bpp, hash_state);

        hash ^= XXH3_64bits_digest(hash_state);
        return hash;
    }

    // texture is arbitrarily swizzled
    // hash completely used block by completely used block
    const uint32_t texture_width = next_power_of_two(width);
    const uint32_t texture_height = next_power_of_two(height);
    const uint32_t texture_size = (texture_width * texture_height * bpp) / 8;
    hash_arbitrary_swizzled(data.get(mem), width, height, texture_width, texture_height, texture_size, hash_state);
    hash ^= XXH3_64bits_digest(hash_state);
    return hash;
}

uint16_t get_upload_mip(const uint16_t true_mip, const uint16_t width, const uint16_t height) {
    uint16_t max_mip_text = std::bit_width(std::min(width, height));
    return std::min(true_mip, max_mip_text);
}

bool has_uploaded_mipmaps(const SceGxmTexture &texture) {
    return get_upload_mip(texture.true_mip_count(), gxm::get_width(texture), gxm::get_height(texture)) > 1;
}

// must walk the same layout as upload_texture
uint32_t texture_source_size(const SceGxmTexture &texture) {
    const auto texture_type = texture.texture_type();
    const bool is_cube = (texture_type == SCE_GXM_TEXTURE_CUBE) || (texture_type == SCE_GXM_TEXTURE_CUBE_ARBITRARY);
    const uint32_t width = gxm::get_width(texture);
    const uint32_t height = gxm::get_height(texture);
    const uint32_t total_mip = get_upload_mip(texture.true_mip_count(), width, height);
    if (total_mip <= 1 && !is_cube)
        return gxm::texture_size_first_mip(texture);

    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(gxm::get_format(texture));
    const uint32_t bpp = gxm::bits_per_pixel(base_format);

    uint32_t face_total_count = 1;
    uint32_t face_align_bytes = 4;
    if (is_cube) {
        face_total_count = 6;

        if (texture.mip_count != 0xF) {
            const bool twok_align_cond1 = width >= 32 && height >= 32 && (bpp <= 8 || gxm::is_block_compressed_format(base_format));
            const bool twok_align_cond2 = width >= 16 && height >= 16 && (bpp == 16 || bpp == 32);
            const bool twok_align_cond3 = width >= 8 && height >= 8 && bpp == 64;

            if (twok_align_cond1 || twok_align_cond2 || twok_align_cond3)
                face_align_bytes = 2048;
        }
    }

    uint32_t layout_width = width;
    uint32_t layout_height = height;
    if (texture.mip_count != 0xF || texture_type != SCE_GXM_TEXTURE_LINEAR) {
        layout_width = next_power_of_two(width);
        layout_height = next_power_of_two(height);
    }

    auto [block_width, block_height] = gxm::get_block_size(base_format);
    const uint32_t block_size = (block_width * block_height * bpp) / 8;
    const uint32_t block_shift = std::bit_width(block_width * block_height) - 1;

    uint32_t align_width = block_width;
    uint32_t align_height = block_height;
    if (texture_type == SCE_GXM_TEXTURE_LINEAR) {
        align_width = std::max(align_width, 8U);
    } else if (texture_type == SCE_GXM_TEXTURE_TILED) {
        align_width = std::max(align_width, 32U);
        align_height = std::max(align_height, 32U);
    }

    // cubes with mips are laid out as if all possible mips were there
    const bool all_mips = is_cube && texture.mip_count != 0xF;

    uint32_t size = 0;
    for (uint32_t face = 0; face < face_total_count; face++) {
        uint32_t mip_width = layout_width;
        uint32_t mip_height = layout_height;
        for (uint32_t mip = 0; mip_width > 0 && mip_height > 0 && (mip < total_mip || all_mips); mip++) {
            const uint32_t nb_pixels = align(mip_width, align_width) * align(mip_height, align_height);
            size += (nb_pixels >> block_shift) * block_size;
            mip_width /= 2;
            mip_height /= 2;
        }
        size = align(size, face_align_bytes);
    }

    return size;
}

uint32_t cube_face_stride(const SceGxmTexture &texture) {
    const auto texture_type = texture.texture_type();
    if (texture_type != SCE_GXM_TEXTURE_CUBE && texture_type != SCE_GXM_TEXTURE_CUBE_ARBITRARY)
        return 0;

    const uint32_t width = gxm::get_width(texture);
    const uint32_t height = gxm::get_height(texture);
    const uint32_t total_mip = get_upload_mip(texture.true_mip_count(), width, height);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(gxm::get_format(texture));
    const uint32_t bpp = gxm::bits_per_pixel(base_format);

    uint32_t face_align_bytes = 4;
    if (texture.mip_count != 0xF) {
        const bool twok_align_cond1 = width >= 32 && height >= 32 && (bpp <= 8 || gxm::is_block_compressed_format(base_format));
        const bool twok_align_cond2 = width >= 16 && height >= 16 && (bpp == 16 || bpp == 32);
        const bool twok_align_cond3 = width >= 8 && height >= 8 && bpp == 64;
        if (twok_align_cond1 || twok_align_cond2 || twok_align_cond3)
            face_align_bytes = 2048;
    }

    const uint32_t layout_width = next_power_of_two(width);
    const uint32_t layout_height = next_power_of_two(height);
    const auto [block_width, block_height] = gxm::get_block_size(base_format);
    const uint32_t block_size = (block_width * block_height * bpp) / 8;
    const uint32_t block_shift = std::bit_width(block_width * block_height) - 1;
    const bool all_mips = texture.mip_count != 0xF;

    uint32_t size = 0;
    uint32_t mip_width = layout_width;
    uint32_t mip_height = layout_height;
    for (uint32_t mip = 0; mip_width > 0 && mip_height > 0 && (mip < total_mip || all_mips); mip++) {
        const uint32_t nb_pixels = align(mip_width, block_width) * align(mip_height, block_height);
        size += (nb_pixels >> block_shift) * block_size;
        mip_width /= 2;
        mip_height /= 2;
    }
    return align(size, face_align_bytes);
}

void finish_writes_to_texture(State &state, MemState &mem, const SceGxmTexture &texture) {
    if (!may_have_unfinished_writes(state))
        return;

    const Address data = texture.data_addr << 2;
    finish_writes_to(state, mem, data, data + texture_source_size(texture));
    const SceGxmTextureBaseFormat format = gxm::get_base_format(gxm::get_format(texture));
    if (gxm::is_paletted_format(format)) {
        const Address palette = texture.palette_addr << 6;
        finish_writes_to(state, mem, palette, palette + (format == SCE_GXM_TEXTURE_BASE_FORMAT_P4 ? 16 : 256) * sizeof(uint32_t));
    }
}
} // namespace texture

using namespace texture;

std::atomic<uint32_t> g_textures_replaced{ 0 };

bool TextureCache::init(const bool hashless_texture_cache, const fs::path &texture_folder, std::string_view game_id, const size_t sampler_cache_size) {
    // With identity memory both backends ask for this (Vulkan unless the GPU
    // shares guest pages): hashing large textures every scene costs a 1 GHz
    // core most of a frame.
    use_protect = hashless_texture_cache;

    content_lookup.clear();

    // initialize the texture queue
    texture_queue.init(TextureCacheSize);
    // set the proper index of each entry
    for (size_t i = 0; i < TextureCacheSize; i++)
        texture_queue.items[i].content.index = static_cast<int>(i);

    // prevent stutter caused by the hashmap resizing
    texture_lookup.reserve(TextureCacheSize);

    use_sampler_cache = sampler_cache_size > 0;
    if (use_sampler_cache) {
        sampler_queue.init(sampler_cache_size);

        for (size_t i = 0; i < sampler_cache_size; i++)
            sampler_queue.items[i].content.index = static_cast<int>(i);

        sampler_lookup.reserve(sampler_cache_size);
    }

    export_folder = texture_folder / "export" / std::string(game_id);
    import_folder = texture_folder / "import" / std::string(game_id);

    refresh_available_textures();

    return true;
}

void TextureCache::upload_texture(const SceGxmTexture &gxm_texture, MemState &mem) {
    R_PROFILE(__func__);

    // the formats of deko3d have the layouts of the Vulkan ones
    bool is_vulkan = (backend != renderer::Backend::OpenGL);

    const SceGxmTextureFormat fmt = gxm::get_format(gxm_texture);
    const SceGxmTextureBaseFormat base_format = gxm::get_base_format(fmt);

    if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV422 && gxm_texture.texture_type() != SCE_GXM_TEXTURE_LINEAR && gxm_texture.texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        LOG_ERROR_ONCE("Unimplemented non-linear YUV422 texture (type 0x{:0X}), please report it to the developers.", fmt::underlying(gxm_texture.texture_type()));
        return;
    }

    uint32_t width = gxm::get_width(gxm_texture);
    uint32_t height = gxm::get_height(gxm_texture);

#ifdef __SWITCH__
    {
        // One line per format/layout pair: narrows wrong colours to the decode path that made them.
        static std::vector<uint64_t> seen_formats;
        const uint64_t key = (static_cast<uint64_t>(fmt) << 32) | static_cast<uint32_t>(gxm_texture.texture_type());
        if (std::find(seen_formats.begin(), seen_formats.end(), key) == seen_formats.end()) {
            seen_formats.push_back(key);
            LOG_INFO("Texture format 0x{:08X} (base 0x{:08X}), layout 0x{:08X}, first seen at {}x{}", static_cast<uint32_t>(fmt),
                static_cast<uint32_t>(base_format), static_cast<uint32_t>(gxm_texture.texture_type()), width, height);
        }
    }
#endif

    if (!export_textures && upload_texture_direct(gxm_texture, mem))
        return;

    const Ptr<uint8_t> data(gxm_texture.data_addr << 2);
    uint8_t *texture_data = data.get(mem);

    if (!texture_data) {
        return;
    }

    const void *pixels = nullptr;

    uint32_t pixels_per_stride = 0;
    uint32_t bpp = gxm::bits_per_pixel(base_format);
    uint32_t bytes_per_pixel = (bpp + 7) >> 3;

    const auto texture_type = gxm_texture.texture_type();
    const bool is_swizzled = (texture_type == SCE_GXM_TEXTURE_SWIZZLED) || (texture_type == SCE_GXM_TEXTURE_CUBE) || (texture_type == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY) || (texture_type == SCE_GXM_TEXTURE_CUBE_ARBITRARY);

    uint32_t mip_index = 0;
    uint32_t total_mip = get_upload_mip(gxm_texture.true_mip_count(), width, height);
    uint32_t face_uploaded_count = 0;
    uint32_t face_total_count;
    uint32_t total_source_so_far = 0;

    // Modified during decompression
    const uint32_t org_width = width;
    const uint32_t org_height = height;

    uint32_t face_align_bytes = 4;

    // > 0 means texture cube
    int upload_type = 0;

    face_total_count = 1;
    if (texture_type == SCE_GXM_TEXTURE_CUBE || texture_type == SCE_GXM_TEXTURE_CUBE_ARBITRARY) {
        upload_type = 1;
        face_total_count = 6;

        if (gxm_texture.mip_count != 0xF) {
            const bool twok_align_cond1 = width >= 32 && height >= 32 && (bpp <= 8 || gxm::is_block_compressed_format(base_format));
            const bool twok_align_cond2 = width >= 16 && height >= 16 && (bpp == 16 || bpp == 32);
            const bool twok_align_cond3 = width >= 8 && height >= 8 && bpp == 64;

            if (twok_align_cond1 || twok_align_cond2 || twok_align_cond3) {
                face_align_bytes = 2048;
            }
        }
    }

    uint32_t layout_width;
    uint32_t layout_height;
    if (gxm_texture.mip_count == 0xF && texture_type == SCE_GXM_TEXTURE_LINEAR) {
        // a mipcount of 0xF means no mips, so for cube and planes, they follow each other directly without padding
        layout_width = width;
        layout_height = height;
    } else {
        layout_width = next_power_of_two(width);
        layout_height = next_power_of_two(height);
    }
    auto [block_width, block_height] = gxm::get_block_size(base_format);
    // block size in bytes
    const uint32_t block_size = (block_width * block_height * bpp) / 8;
    // from the number of pixels in a mipmap, we can get the number of blocks by shifting to the right by block_shift
    const uint32_t block_shift = std::bit_width(block_width * block_height) - 1;

    uint32_t align_width = block_width;
    uint32_t align_height = block_height;
    if (texture_type == SCE_GXM_TEXTURE_LINEAR) {
        align_width = std::max(align_width, 8U);
    } else if (texture_type == SCE_GXM_TEXTURE_TILED) {
        align_width = std::max(align_width, 32U);
        align_height = std::max(align_height, 32U);
    }

    const uint32_t org_layout_width = layout_width;
    const uint32_t org_layout_height = layout_height;

    while (face_uploaded_count < face_total_count && org_width > 0 && org_height > 0) {
        pixels = texture_data;

        // the conversions below change them, the next mip starts again from the guest format
        bpp = gxm::bits_per_pixel(base_format);
        bytes_per_pixel = (bpp + 7) >> 3;

        SceGxmTextureBaseFormat upload_format = base_format;
        uint32_t memory_height = height;

        // Get pixels per stride
        pixels_per_stride = width;
        switch (texture_type) {
        case SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY:
        case SCE_GXM_TEXTURE_CUBE_ARBITRARY:
            pixels_per_stride = next_power_of_two(width);
            memory_height = next_power_of_two(height);
            break;
        case SCE_GXM_TEXTURE_LINEAR_STRIDED:
            pixels_per_stride = gxm::get_stride_in_bytes(gxm_texture) / bytes_per_pixel;
            if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P4 || gxm::is_etc_format(base_format)) // 4 bits per pixel, therefore bytes_per_pixel should be 0.5 and not 1, correct it here
                pixels_per_stride *= 2;
            break;
        default:
            break;
        }
        pixels_per_stride = align(pixels_per_stride, align_width);
        memory_height = align(memory_height, align_height);

        {
            // bpp may retain the expanded palette size from the previous mip.
            uint32_t src_read_size = (pixels_per_stride * memory_height * gxm::bits_per_pixel(base_format)) / 8;
            // The last row ends past the stride if the texture is wider than it
            if (texture_type == SCE_GXM_TEXTURE_LINEAR_STRIDED && pixels_per_stride < width)
                src_read_size += (width - pixels_per_stride) * gxm::bits_per_pixel(base_format) / 8;
            const Address src_address = (gxm_texture.data_addr << 2) + total_source_so_far;
            if (!is_valid_addr_len(mem, src_address, src_read_size)) {
                LOG_WARN_ONCE("Texture upload source is not in valid memory (addr=0x{:08X} size={}), skipping upload", src_address, src_read_size);
                break;
            }
        }

        // The rows of a texture that is wider than its stride overlap, which no host API can read
        if (texture_type == SCE_GXM_TEXTURE_LINEAR_STRIDED && pixels_per_stride < width && block_width == 1 && !gxm::is_yuv_format(base_format)) {
            const uint32_t stride = gxm::get_stride_in_bytes(gxm_texture);
            const uint32_t row_size = width * bytes_per_pixel;
            texture_pixels_lineared.resize(row_size * height);
            for (uint32_t row = 0; row < height; row++)
                memcpy(texture_pixels_lineared.data() + row * row_size, static_cast<const uint8_t *>(pixels) + row * stride, row_size);
            pixels = texture_pixels_lineared.data();
            pixels_per_stride = width;
        }

        // perform all needed conversions (formats not supported by modern GPUs)
        switch (base_format) {
        case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P8) {
                palette_texture_to_rgba_8(reinterpret_cast<uint32_t *>(texture_data_decompressed.data()),
                    static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, get_texture_palette(gxm_texture, mem));
            } else {
                palette_texture_to_rgba_4(reinterpret_cast<uint32_t *>(texture_data_decompressed.data()),
                    static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, get_texture_palette(gxm_texture, mem));
            }
            pixels = texture_data_decompressed.data();
            bytes_per_pixel = 4;
            bpp = 32;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
        case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
        case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
        case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
            if (support_pvrt) {
                LOG_INFO_ONCE("Your device support SCE_GXM_TEXTURE_BASE_FORMAT_PVRT");
                break;
            }
            if (!is_swizzled)
                LOG_ERROR_ONCE("Unhandled non-swizzled PVRT format, please report it to the developers");

            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            // this actually also unswizzles the texture
            decompress_compressed_texture(base_format, texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            bytes_per_pixel = 4;
            bpp = 32;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            pixels = texture_data_decompressed.data();
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2:
            // Convert U8U3U3U2 to U8U8U8U8
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_U8U3U3U2_to_U8U8U8U8(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            pixels = texture_data_decompressed.data();
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            bytes_per_pixel = 4;
            bpp = 32;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10:
            // Both backends store this format as RGBA16F, so the texels always have to be converted.
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 8);
            convert_u2f10f10f10_to_f16f16f16f16(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height, fmt);
            pixels = texture_data_decompressed.data();
            bytes_per_pixel = 8;
            bpp = 64;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_x8u24_to_f32(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height, fmt);
            pixels = texture_data_decompressed.data();
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_F32;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
            // Convert F32M to F32
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_f32m_to_f32(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            pixels = texture_data_decompressed.data();
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_F32;
            break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2:
        case SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3: {
            const bool is_p3 = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P3;
            const auto yuv_swizzle = static_cast<SceGxmTextureSwizzleYUV420Mode>(fmt & SCE_GXM_TEXTURE_SWIZZLE_MASK);
            const bool v_plane_first = is_p3 && (yuv_swizzle == SCE_GXM_TEXTURE_SWIZZLE_YVU_CSC0 || yuv_swizzle == SCE_GXM_TEXTURE_SWIZZLE_YVU_CSC1);
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            yuv420_texture_to_rgb(yuv_conversion_cache, texture_data_decompressed.data(),
                static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, layout_width, layout_height,
                is_p3, v_plane_first);
            pixels = texture_data_decompressed.data();
            bpp = 32;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        }
        case SCE_GXM_TEXTURE_BASE_FORMAT_YUV422:
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            yuv422_texture_to_rgba(texture_data_decompressed.data(), static_cast<const uint8_t *>(pixels), pixels_per_stride, memory_height, fmt);
            pixels = texture_data_decompressed.data();
            bytes_per_pixel = 4;
            bpp = 32;
            upload_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
            break;
        default:
            break;
        }

        if (texture_type == SCE_GXM_TEXTURE_TILED && gxm::is_etc_format(base_format))
            // the 4 bits per pixel tiled converter does nothing, use the blocks as they are rather than a stale buffer
            LOG_ERROR_ONCE("Unhandled tiled ETC1 format, please report it to the developers");

        if (texture_type != SCE_GXM_TEXTURE_LINEAR && texture_type != SCE_GXM_TEXTURE_LINEAR_STRIDED && !gxm::is_pvrt_format(base_format)
            && !(texture_type == SCE_GXM_TEXTURE_TILED && gxm::is_etc_format(base_format))) {
            // Convert data to linear layout
            texture_pixels_lineared.resize(pixels_per_stride * memory_height * bytes_per_pixel);

            if (is_swizzled && (gxm::is_bcn_format(base_format) || gxm::is_etc_format(base_format)))
                // just unswizzle the blocks
                resolve_z_order_compressed_texture(base_format, texture_pixels_lineared.data(), pixels, pixels_per_stride, memory_height);
            else if (bpp % 8 == 0) {
                const layout::Image image{ is_swizzled ? layout::Type::Swizzled : layout::Type::Tiled, pixels_per_stride, memory_height,
                    pixels_per_stride, bpp / 8 };
                layout::to_linear(image, static_cast<const uint8_t *>(pixels), texture_pixels_lineared.data(), pixels_per_stride * (bpp / 8),
                    { 0, 0, pixels_per_stride, memory_height });
            }

            pixels = texture_pixels_lineared.data();
        }

        const bool is_etc = gxm::is_etc_format(base_format);
        if (is_etc ? !support_etc : (!support_dxt && gxm::is_bcn_format(base_format))) {
            // decompress the texture
            const int num_comp = is_etc ? 4 : gxm::get_num_components(base_format);
            texture_data_decompressed.resize(pixels_per_stride * memory_height * num_comp);
            decompress_compressed_texture(base_format, texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            pixels = texture_data_decompressed.data();
            bpp = num_comp * 8;
            upload_format = get_matching_decompressed_format(base_format);
        }

        const void *upload_pixels = pixels;
        SceGxmTextureBaseFormat gpu_format = upload_format;
        if (is_expanded_to_u8u8u8u8(base_format)) {
            // Only the upload is converted, exports keep the guest layout.
            texture_data_decompressed.resize(static_cast<size_t>(pixels_per_stride) * memory_height * 4);
            convert_to_u8u8u8u8(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height, fmt);
            upload_pixels = texture_data_decompressed.data();
            gpu_format = SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;
        } else if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10 && has_low_alpha(fmt)) {
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_u10u10u10u2_to_u2u10u10u10(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            upload_pixels = texture_data_decompressed.data();
        } else if (base_format == SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10 && (fmt & SCE_GXM_TEXTURE_SWIZZLE_MASK) == SCE_GXM_TEXTURE_SWIZZLE3_RGB) {
            texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
            convert_f11f11f10_to_f10f11f11(texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
            upload_pixels = texture_data_decompressed.data();
        }

        upload_texture_impl(gpu_format, width, height, mip_index, upload_pixels, upload_type, pixels_per_stride);
        if (export_textures) {
            if (is_etc && support_etc) {
                // DDS has no ETC format, export the decoded texture
                texture_data_decompressed.resize(pixels_per_stride * memory_height * 4);
                decompress_compressed_texture(base_format, texture_data_decompressed.data(), pixels, pixels_per_stride, memory_height);
                export_texture_impl(SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8, width, height, mip_index, texture_data_decompressed.data(), upload_type, pixels_per_stride);
            } else {
                export_texture_impl(upload_format, width, height, mip_index, pixels, upload_type, pixels_per_stride);
            }
        }

        const uint32_t nb_pixels = align(layout_width, align_width) * align(layout_height, align_height);
        const uint32_t mip_size = (nb_pixels >> block_shift) * block_size;
        texture_data += mip_size;
        total_source_so_far += mip_size;

        mip_index++;
        width /= 2;
        height /= 2;
        layout_width /= 2;
        layout_height /= 2;

        if (mip_index == total_mip) {
            if ((texture_type == SCE_GXM_TEXTURE_CUBE || texture_type == SCE_GXM_TEXTURE_CUBE_ARBITRARY) && gxm_texture.mip_count != 0xF) {
                // we must do as if all possible mips are here
                while (layout_width > 0 && layout_height > 0) {
                    const uint32_t nb_pixels = align(layout_width, align_width) * align(layout_height, align_height);
                    const uint32_t mip_size = (nb_pixels >> block_shift) * block_size;
                    texture_data += mip_size;
                    total_source_so_far += mip_size;
                    layout_width /= 2;
                    layout_height /= 2;
                }
            }

            mip_index = 0;
            face_uploaded_count++;

            layout_width = org_layout_width;
            layout_height = org_layout_height;
            width = org_width;
            height = org_height;

            upload_type++;

            uint32_t source_unaligned_size = total_source_so_far;
            total_source_so_far = align(total_source_so_far, face_align_bytes);

            texture_data += total_source_so_far - source_unaligned_size;
        }
    }

    texture_data_decompressed.trim();
    texture_pixels_lineared.trim();
}

// remove everything related to the sampler state
static constexpr TextureGxmDataRepr default_texture_mask = {
    0x981E0000,
    0xFFFFFFFF,
    0xFFFFFFFC,
    0xF3FFFFFF
};
static constexpr TextureGxmDataRepr strided_texture_mask = {
    0x9FFE0E06,
    0xFFFFFFFF,
    0xFFFFFFFC,
    0xF3FFFFFF
};

// hash_texture_data gives 0 for memory that is not mapped
static constexpr uint64_t unreadable_texture_hash = 0 ^ 1;

// Everything about the picture but its address. Two textures with the same key have the same image.
static uint64_t get_content_key(TextureGxmDataRepr texture_repr, const uint32_t texture_size, const uint64_t hash) {
    texture_repr[2] = 0;
    const std::array<uint64_t, 4> content = { hash, texture_size, uint64_t(texture_repr[0]) << 32 | texture_repr[1], texture_repr[3] };
    return std::max<uint64_t>(change_hash(content.data(), sizeof(content)), 1);
}

TextureCacheInfo *TextureCache::find_content(const TextureGxmDataRepr &texture_repr, const uint32_t texture_size, const uint64_t hash) {
    const auto it = content_lookup.find(get_content_key(texture_repr, texture_size, hash));
    if (it == content_lookup.end())
        return nullptr;

    // An image used since guest memory last changed still belongs to its address: taking it would make
    // two textures with the same picture steal it from each other, with a new hash for each draw.
    TextureCacheInfo *const info = it->second;
    if (info->hashed_generation == hash_generation)
        return nullptr;

    const TextureGxmDataRepr found_repr = std::bit_cast<TextureGxmDataRepr>(info->texture);
    const bool same_content = info->hash == hash && info->texture_size == texture_size && !info->is_imported
        && found_repr[0] == texture_repr[0] && found_repr[1] == texture_repr[1] && found_repr[3] == texture_repr[3];
    return same_content ? info : nullptr;
}

void TextureCache::remember_content(TextureCacheInfo &info) {
    info.content_key = get_content_key(std::bit_cast<TextureGxmDataRepr>(info.texture), info.texture_size, info.hash);
    content_lookup[info.content_key] = &info;
}

void TextureCache::forget_content(TextureCacheInfo &info) {
    if (info.content_key == 0)
        return;
    // another image can have taken its place
    const auto it = content_lookup.find(info.content_key);
    if (it != content_lookup.end() && it->second == &info)
        content_lookup.erase(it);
    info.content_key = 0;
}

#ifdef VITA3K_IDENTITY_MEMORY
// The bytes of [start, end) outside the write-protected [protect_begin,
// protect_end): its partial first and last pages.
static uint64_t hash_texture_edges(Address start, Address end, Address protect_begin, Address protect_end, const MemState &mem) {
    uint64_t hash = 0;
    if (protect_begin > start)
        hash = hash_data(Ptr<const uint8_t>(start).get(mem), protect_begin - start);
    if (end > protect_end)
        hash = hash * 31 + hash_data(Ptr<const uint8_t>(protect_end).get(mem), end - protect_end);
    return hash;
}
#endif

uint64_t TextureCache::get_palette_hash(const SceGxmTexture &gxm_texture, const MemState &mem) {
    const auto base_format = gxm::get_base_format(gxm::get_format(gxm_texture));
    if (!gxm::is_paletted_format(base_format) || gxm_texture.palette_addr == 0)
        return 0;
    const size_t colors = base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P4 ? 16 : 256;
    return change_hash(texture::get_texture_palette(gxm_texture, mem), colors * sizeof(uint32_t));
}

// All-Stars animates one index image with many palette addresses. Each 2048-square
// variant costs 21.3 MiB after expansion. Keep the full key for simultaneous
// bindings, but recycle the oldest of eight variants on a miss. Normal Deko
// replacement defers the old image until all recorded draws have finished.
static TextureCacheInfo *oldest_palette_variant(lru::Queue<TextureCacheInfo> &queue, SceGxmTexture texture) {
    constexpr unsigned max_variants = 8;
    texture.palette_addr = 0;
    const auto key = std::bit_cast<TextureGxmDataRepr>(texture);
    TextureCacheInfo *oldest = nullptr;
    unsigned count = 0;
    auto *item = queue.head->prev;
    for (size_t i = 0; i < queue.items.size(); ++i, item = item->prev) {
        auto &info = item->content;
        if (!info.texture_size || info.texture.data_addr != texture.data_addr)
            continue;
        auto candidate = info.texture;
        candidate.palette_addr = 0;
        if (std::bit_cast<TextureGxmDataRepr>(candidate) != key)
            continue;
        if (!oldest)
            oldest = &info;
        if (++count == max_variants)
            return oldest;
    }
    return nullptr;
}

void TextureCache::cache_and_bind_texture(const SceGxmTexture &gxm_texture, MemState &mem) {
    R_PROFILE(__func__);

    size_t index = 0;
    bool configure = false;
    bool upload = false;

    // Try to find GXM texture in cache.
    int cached_gxm_texture_index = -1;
    TextureGxmDataRepr texture_repr = std::bit_cast<TextureGxmDataRepr>(gxm_texture);
    if (use_sampler_cache) {
        // remove the sampler state from the representation
        const TextureGxmDataRepr &mask = (gxm_texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) ? strided_texture_mask : default_texture_mask;
        for (int i = 0; i < 4; i++)
            texture_repr[i] &= mask[i];
    }
    const auto base_format = gxm::get_base_format(gxm::get_format(gxm_texture));
    const bool paletted = gxm::is_paletted_format(base_format) && gxm_texture.palette_addr != 0;
    const uint64_t palette_hash = get_palette_hash(gxm_texture, mem);
    // the hash must cover everything that an upload reads
    const auto can_reuse_content = [&](const uint32_t texture_size, const uint64_t hash) {
        return use_sampler_cache && !import_textures && !export_textures && gxm_texture.data_addr != 0 && hash != unreadable_texture_hash
            && !gxm::is_paletted_format(base_format) && !gxm::is_yuv_format(base_format) && texture_source_size(gxm_texture) <= texture_size;
    };

    auto gxm_it = texture_lookup.find(texture_repr);
    if (gxm_it != texture_lookup.end())
        // we found the texture in the cache
        cached_gxm_texture_index = gxm_it->second->index;

    Address range_protect_begin = 0;
    Address range_protect_end = 0;

    TextureCacheInfo *info;
    if (cached_gxm_texture_index == -1) {
        // Texture not found in cache.
        // Hash all mip levels, falling back to the first when the full range is unmapped.
        uint32_t texture_size = gxm::texture_size(gxm_texture);
        if (texture_size > 0 && !is_valid_addr_len(mem, gxm_texture.data_addr << 2, texture_size))
            texture_size = gxm::texture_size_first_mip(gxm_texture);

        // the xor 1 is to make sure it won't be the same as hash_texture_nostride
        const uint64_t hash = import_textures || export_textures
            ? hash_texture_nostride(gxm_texture, mem)
            : hash_texture_data(gxm_texture, texture_size, mem) ^ 1;

        // Games move their textures in memory: the picture can already be there for another address.
        info = can_reuse_content(texture_size, hash) ? find_content(texture_repr, texture_size, hash) : nullptr;
        if (!info) {
            if (backend == Backend::Deko3D && paletted && base_format == SCE_GXM_TEXTURE_BASE_FORMAT_P8
                && gxm::get_width(gxm_texture) >= 2048 && gxm::get_height(gxm_texture) >= 2048)
                info = oldest_palette_variant(texture_queue, std::bit_cast<SceGxmTexture>(texture_repr));
            if (info)
                LOG_INFO_ONCE("DK P8: recycling the oldest of eight large palette variants");
            else {
                info = texture_queue.get_lru();
                if (info->texture_size > 0)
                    LOG_WARN_ONCE("Texture cache is full. Starting to replace textures");
            }
            if (info->texture_size > 0) {
                g_textures_replaced.fetch_add(1, std::memory_order_relaxed);
            }

            configure = true;
            upload = true;
        }
        // A used entry leaves the lookup even when its texture's size came out 0: its
        // key stayed there before and later found this entry while it held another
        // texture (wrong textures once the cache had filled).
#ifdef VITA3K_IDENTITY_MEMORY
        // A rotating palette can replace the entry without a write to the
        // shared index pages. Do not accumulate callbacks for its old keys.
        if (info->protect_id) {
            remove_protect_by_id(mem, align(static_cast<Address>(info->texture.data_addr << 2), mem.host_page_size), info->protect_id);
            info->protect_id = 0;
        }
#endif
        const auto old_it = texture_lookup.find(std::bit_cast<TextureGxmDataRepr>(info->texture));
        if (old_it != texture_lookup.end() && old_it->second == info)
            texture_lookup.erase(old_it);
        info->texture_size = texture_size;
        index = info->index;
        texture_lookup[texture_repr] = info;
        // use the texture_repr representation, it contains everything we need and we can use it to erase the key
        // from texture_lookup later
        info->texture = std::bit_cast<SceGxmTexture>(texture_repr);

        // To prevent protecting too commonly accessed data that belongs to the page where the texture also resides
        // (for example, uniform buffer value and texture data got mixed, so page faults are triggered too many, it's not always good).
        // This works under the assumption that once this big enough texture decided to modify. It will have to modify either all of its data,
        // or replace with an entire new texture.
        // GPU writes bypass page protection, so textures still need hashing.
        if (use_protect && info->texture_size >= mem.host_page_size * 4) {
            range_protect_begin = align(gxm_texture.data_addr << 2, mem.host_page_size);
            range_protect_end = align_down((gxm_texture.data_addr << 2) + info->texture_size, mem.host_page_size);
        }

#ifdef VITA3K_IDENTITY_MEMORY
        // With protection (see init) every change to a large texture is seen;
        // small ones are hashed.
        info->use_hash = range_protect_end <= range_protect_begin;
#else
        info->use_hash = true;
#endif
        info->hash = hash;
        info->hashed_generation = hash_generation;
    } else {
        // Texture is cached.
        index = cached_gxm_texture_index;
        info = gxm_it->second;
        configure = false;
        if (info->use_hash && info->hashed_generation == hash_generation) {
            // already hashed and uploaded since guest memory last changed
            // (a palette change is still caught below)
            upload = false;
        } else if (info->use_hash) {
            info->hashed_generation = hash_generation;
            const uint64_t previous_hash = info->hash;
            if (import_textures || export_textures)
                info->hash = hash_texture_nostride(gxm_texture, mem);
            else
                info->hash = hash_texture_data(gxm_texture, info->texture_size, mem) ^ 1;

            upload = previous_hash != info->hash;
        } else {
            range_protect_begin = align(gxm_texture.data_addr << 2, mem.host_page_size);
            range_protect_end = align_down((gxm_texture.data_addr << 2) + info->texture_size, mem.host_page_size);
            upload = info->dirty;
#ifdef VITA3K_IDENTITY_MEMORY
            // The unprotected edges, once per generation like a hash.
            if (!upload && info->hashed_generation != hash_generation) {
                info->hashed_generation = hash_generation;
                const Address start = gxm_texture.data_addr << 2;
                upload = hash_texture_edges(start, start + info->texture_size, range_protect_begin, range_protect_end, mem) != info->edge_hash;
            }
#endif
        }
    }
    if (paletted && info->palette_hash != palette_hash) {
        upload = true;
        // the image can also be bound with another sampler, for the colors that it had
        info->version++;
    }
    info->palette_hash = palette_hash;
    current_info = info;

    if (gxm_texture.data_addr == 0) {
        upload = false;
    }

    if (upload && !info->use_hash && (import_textures || export_textures)) {
        // we still need to get a hash of the texture
        info->hash = hash_texture_nostride(gxm_texture, mem);
    }

    // A write to the texture marks it dirty from now on
    const auto protect_texture = [&]() {
        info->dirty = false;
#ifdef VITA3K_IDENTITY_MEMORY
        const Address start = gxm_texture.data_addr << 2;
        info->edge_hash = hash_texture_edges(start, start + info->texture_size, range_protect_begin, range_protect_end, mem);
#endif
        uint64_t *watch = nullptr;
#ifdef VITA3K_IDENTITY_MEMORY
        if (info->protect_id)
            remove_protect_by_id(mem, range_protect_begin, info->protect_id);
        watch = &info->protect_id;
#endif
        add_protect(mem, range_protect_begin, range_protect_end - range_protect_begin, MemPerm::ReadOnly, [info, texture_repr](Address, bool) {
            if (memcmp(&info->texture, &texture_repr, sizeof(SceGxmTexture)) == 0) {
                info->dirty = true;
            }

            return true;
        }, {}, watch);
    };

    importing_texture = false;
    if (upload && import_textures) {
        auto it = available_textures_hash.find(info->hash);
        if (it != available_textures_hash.end()) {
            importing_texture = true;
            loading_texture = it->second;
            // always configure for replacement texture (although it may have no effect)
            // the reason being that we may have two replacement textures for the same gxm identifier
            // with different dimensions, so we can't assume
            configure = true;
        }
    }

    if (upload && !importing_texture && info->is_imported)
        configure = true;

    select(index, gxm_texture);

    if (configure) {
        info->version++;
        bool need_configure = true;

        if (importing_texture)
            need_configure = !import_configure_texture();

        if (need_configure) {
            configure_texture(gxm_texture);
            importing_texture = false;
            info->is_imported = false;
        }
    }
    if (upload) {
        if (export_textures && !importing_texture)
            export_select(gxm_texture);

        forget_content(*info);
        if (importing_texture)
            import_upload_texture();
        else
            upload_texture(gxm_texture, mem);
        // a protected texture is only hashed when it is new
        if ((info->use_hash || cached_gxm_texture_index == -1) && can_reuse_content(info->texture_size, info->hash))
            remember_content(*info);

        if (!info->use_hash)
            protect_texture();

        upload_done();
        if (export_textures && !importing_texture)
            export_done();
        if (importing_texture)
            import_done();
    } else if (cached_gxm_texture_index == -1 && !info->use_hash) {
        // the picture was there already, for another address
        protect_texture();
    }
    importing_texture = false;

    // set the texture as the mru
    texture_queue.set_as_mru(info);

    // retrieve the appropriate sampler if needed
    if (use_sampler_cache)
        cache_and_bind_sampler(gxm_texture, !texture_supports_linear_filter(), info->is_imported ? info->mip_count > 1 : has_uploaded_mipmaps(gxm_texture));
}

int TextureCache::cache_and_bind_sampler(const SceGxmTexture &gxm_texture, bool force_nearest, bool has_mipmaps) {
    uint32_t compact_repr = 0;
    if (gxm_texture.texture_type() != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        compact_repr = 0b01
            | (gxm_texture.vaddr_mode << 2)
            | (gxm_texture.uaddr_mode << 5)
            | (gxm_texture.mip_filter << 8)
            | (gxm_texture.min_filter << 9)
            | (gxm_texture.mag_filter << 11)
            | (gxm_texture.lod_bias << 13)
            | (gxm_texture.lod_min0 << 19)
            | (gxm_texture.lod_min1 << 21);
    } else {
        // has a special representation
        compact_repr = 0b11
            | (gxm_texture.vaddr_mode << 2)
            | (gxm_texture.uaddr_mode << 5)
            | (gxm_texture.mag_filter << 8);
    }

    // the format of the bound image can't be linearly filtered (this includes depth on some GPUs)
    compact_repr |= (static_cast<uint32_t>(force_nearest) << 23);
    // anisotropic filtering is only applied to mipmapped textures
    compact_repr |= (static_cast<uint32_t>(has_mipmaps) << 24);

    auto it = sampler_lookup.find(compact_repr);
    if (it != sampler_lookup.end()) {
        sampler_queue.set_as_mru(it->second);
        last_bound_sampler_index = it->second->index;
        return last_bound_sampler_index;
    }

    // we didn't find a matching sampler, create a new one
    sampler_changes++;
    SamplerCacheInfo *info = sampler_queue.get_lru();
    if (info->value != 0) {
        // the compact representation can never be 0, so we can erase the previous value
        sampler_lookup.erase(info->value);
    }

    sampler_queue.set_as_mru(info);
    sampler_lookup[compact_repr] = info;

    info->value = compact_repr;
    configure_sampler(info->index, gxm_texture, force_nearest, has_mipmaps);
    last_bound_sampler_index = info->index;
    return last_bound_sampler_index;
}

} // namespace renderer
