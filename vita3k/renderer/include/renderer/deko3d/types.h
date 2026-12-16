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

#include <renderer/deko3d/gxm_to_deko3d.h>
#include <renderer/deko3d/memory.h>

#include <renderer/overlap.h>
#include <renderer/texture/readback.h>
#include <renderer/texture_cache.h>
#include <renderer/types.h>
#include <shader/uniform_block.h>

#include <array>
#include <deque>
#include <functional>
#include <map>
#include <variant>
#include <vector>

struct MemState;

namespace renderer::deko3d {

struct DKContext;
struct DKState;
struct DKRenderTarget;

// A texture handle has 20 bits for its image and 12 for its sampler
constexpr uint32_t IMAGE_DESCRIPTOR_COUNT = 16384;
constexpr uint32_t SAMPLER_DESCRIPTOR_COUNT = 1024;
// slot 0 of both tables is for the units the game left empty
constexpr uint32_t BLANK_IMAGE_SLOT = 0;
constexpr uint32_t DEFAULT_SAMPLER_SLOT = 0;
// the last samplers are the renderer's own
constexpr uint32_t RENDERER_SAMPLER_COUNT = 8;
constexpr uint32_t TEXTURE_SAMPLER_COUNT = SAMPLER_DESCRIPTOR_COUNT - 1 - RENDERER_SAMPLER_COUNT;
// clamped to the edge, first level only
constexpr uint32_t NEAREST_SAMPLER_SLOT = SAMPLER_DESCRIPTOR_COUNT - 1;
constexpr uint32_t LINEAR_SAMPLER_SLOT = SAMPLER_DESCRIPTOR_COUNT - 2;
constexpr uint32_t OVERLAY_SAMPLER_SLOT = SAMPLER_DESCRIPTOR_COUNT - RENDERER_SAMPLER_COUNT;

enum RingIndex : size_t {
    RING_VERTEX,
    RING_INDEX,
    RING_UNIFORM,
    RING_STAGING,
    RING_READBACK,
    RING_COUNT
};

// 3D engine methods written directly, as the library sets these two wrong
constexpr uint32_t METHOD_BLEND_ALPHA_DST = 0x20010786;
constexpr uint32_t METHOD_USER_CLIP_ENABLE = 0x20010544;

constexpr uint32_t MAX_SUBMISSIONS = 128;
constexpr uint32_t COMMAND_CHUNK_SIZE = 64 * 1024;
// dkCmdBufBindVtxBuffers reserves 5 words a buffer and writes 6, past the end of the chunk
constexpr uint32_t COMMAND_CHUNK_SLACK = 256;

struct Image {
    DkImage handle{};
    Allocation memory;
    DkImageFormat format = DkImageFormat_None;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mip_levels = 1;
    bool is_cube = false;
    // 0 when it is not an array
    uint32_t array_layers = 0;
    // of its sampled view in the image table
    uint32_t slot = BLANK_IMAGE_SLOT;

    explicit operator bool() const {
        return static_cast<bool>(memory);
    }

    DkImageView view() const {
        DkImageView result;
        dkImageViewDefaults(&result, &handle);
        return result;
    }
};

struct TextureCacheEntry {
    Image image;
    Swizzle swizzle = rgba_mapping;
};

struct DKTextureCache : public TextureCache {
    DKState &state;

    std::array<TextureCacheEntry, TextureCacheSize> textures;
    TextureCacheEntry *current_texture = nullptr;

    explicit DKTextureCache(DKState &state);

    bool init(const bool hashless_texture_cache, const fs::path &texture_folder, const std::string_view game_id);
    void select(size_t index, const SceGxmTexture &texture) override;
    void configure_texture(const SceGxmTexture &texture) override;
    bool upload_texture_direct(const SceGxmTexture &texture, const MemState &mem) override;
    void upload_texture_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, uint32_t mip_index, const void *pixels, int face, uint32_t pixels_per_stride) override;
    void upload_done() override;

    void configure_sampler(size_t index, const SceGxmTexture &texture, bool no_linear, bool has_mipmaps) override;
    bool texture_supports_linear_filter() override;

    void import_configure_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, bool is_srgb, uint16_t nb_components, uint16_t mipcount, bool swap_rb) override;

    // slot 0 is the default sampler
    uint32_t get_retrieved_sampler() const {
        return static_cast<uint32_t>(last_bound_sampler_index) + 1;
    }

    void cleanup();

private:
    void create_texture_image(DkImageFormat format, uint32_t width, uint32_t height, uint16_t mip_count, bool is_cube, const Swizzle &swizzle, uint32_t flags = 0);
};

// Guest memory mapped for the GPU. With a block, its pages are imported and read without a copy.
struct MappedMemory {
    Address address = 0;
    uint32_t size = 0;
    Block block;
};

// Use the samples-passed counter to implement the visibility buffer
struct VisibilityBuffer {
    Address address = 0;
    uint32_t size = 0;
    // the last scene that wrote each entry
    std::vector<uint64_t> result_scenes;
};

// The samples a query passed are the difference of two reports of the counter
struct VisibilityQuery {
    // in the visibility buffer
    Address address;
    bool increment;
    // the scene already wrote the entry
    bool accumulate;
    DkGpuAddr report_address;
    // {counter, timestamp} before and after its draws
    const uint64_t *reports;
};

// Requests for the wait thread, which handles them in order
struct FenceWaitRequest {
    DkFence fence;
};

struct NotificationRequest {
    SceGxmNotification notifications[2];
};

struct SyncSignalRequest {
    SceGxmSyncObject *sync;
    uint32_t timestamp;
};

struct ColorSurfaceCacheInfo;

// copy what the GPU wrote to guest memory
struct BufferSyncRequest {
    Address location;
    const uint8_t *source;
    uint32_t size;
    renderer::texture::ReadbackRows rows;
    ColorSurfaceCacheInfo *cache_info = nullptr;
    uint32_t generation = 0;
    uint32_t sync_generation = 0;
    bool partial = false;
};

// write the visibility buffer entries of a scene
struct VisibilityResolveRequest {
    std::vector<VisibilityQuery> *queries;
};

// the readback ring is free up to head
struct ReadbackDoneRequest {
    uint64_t head;
};

struct PostSurfaceSyncRequest {
    ColorSurfaceCacheInfo *cache_info;
    // drops the request if the surface was destroyed since
    uint32_t generation;
    // skips recording synced_hash if the surface was bound again since
    uint32_t sync_generation;
    DkScissor rect;
    // in the format of its image
    const uint8_t *source;
    uint32_t source_size;
    // the rest of guest memory is behind the image
    bool partial;
};

using CallbackRequestFunction = std::function<void()>;
struct CallbackRequest {
    CallbackRequestFunction *callback;
    bool wait_for_gpu = false;
};

struct DisplayFrameDoneRequest {
    uint64_t frame_id;
};

using WaitThreadRequest = std::variant<
    FenceWaitRequest,
    NotificationRequest,
    SyncSignalRequest,
    BufferSyncRequest,
    VisibilityResolveRequest,
    ReadbackDoneRequest,
    PostSurfaceSyncRequest,
    CallbackRequest,
    DisplayFrameDoneRequest>;

struct Submission {
    DkFence fence{};
    bool pending = false;
    std::array<uint64_t, RING_COUNT> ring_heads{};
    // offsets in the command blocks
    std::vector<std::pair<uint32_t, uint32_t>> command_chunks;
    // run once the GPU is done with it
    std::vector<std::function<void()>> cleanups;
};

struct DKContext : public renderer::Context {
    DKState &state;
    MemState &mem;

    uint64_t scene_timestamp = 1;
    // Unlike scene_timestamp, recording splits do not advance the logical GXM scene.
    uint64_t gxm_scene_id = 0;

    bool scene_wrote_depth = false;
    bool scene_has_unsynced_color_draw = false;
    uint64_t draw_sequence = 0;
    int32_t draw_rect_x0 = INT32_MAX;
    int32_t draw_rect_y0 = INT32_MAX;
    int32_t draw_rect_x1 = 0;
    int32_t draw_rect_y1 = 0;
    // the same for the draws of at most surface_sync_max_pixels
    int32_t small_draw_x0 = INT32_MAX;
    int32_t small_draw_y0 = INT32_MAX;
    int32_t small_draw_x1 = 0;
    int32_t small_draw_y1 = 0;

    // last lookups of textures that are not surfaces, valid until the scene, the guest memory or the cache changes
    struct BoundTexture {
        std::array<uint32_t, 4> descriptor{};
        uint64_t scene_timestamp = 0;
        uint64_t hash_generation = 0;
        uint64_t cache_changes = 0;
        uint64_t palette_hash = 0;
        DkResHandle handle = 0;
    };
    std::array<BoundTexture, 512> bound_textures;

    // std::log2 of the resolution multiplier, too slow to compute for each draw
    float lod_res_multiplier = 1.0f;
    float surface_lod = 0.0f;

    // 0 when the game never set the unit
    std::array<DkResHandle, SCE_GXM_MAX_TEXTURE_UNITS> vertex_textures{};
    std::array<DkResHandle, SCE_GXM_MAX_TEXTURE_UNITS> fragment_textures{};
    bool vertex_textures_dirty = true;
    bool fragment_textures_dirty = true;
    uint16_t last_vertex_texture_count = 0;
    uint16_t last_fragment_texture_count = 0;

    // uniform buffers of the draw being prepared, 0 if not allocated yet
    DkGpuAddr vertex_uniform_address = 0;
    uint8_t *vertex_uniform_data = nullptr;
    uint32_t vertex_uniform_size = 0;
    DkGpuAddr fragment_uniform_address = 0;
    uint8_t *fragment_uniform_data = nullptr;
    uint32_t fragment_uniform_size = 0;
    // for programs that read them as storage buffers
    std::array<DkBufExtents, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> vertex_storage{};
    std::array<DkBufExtents, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> fragment_storage{};
    bool has_storage = false;

    // per-scene cache of read-only storage buffer copies placed in RING_VERTEX, so hot
    // frame-wide buffers (like global lighting tables) are copied once per scene instead
    // of once per draw
    struct StorageCopy {
        Address address = 0;
        uint32_t size = 0;
        uint64_t scene_timestamp = 0;
        uint64_t submission_head = 0;
        uint64_t generation = 0;
        // head of the ring before the copy was allocated
        uint64_t ring_position = 0;
        DkGpuAddr copy = 0;
    };
    std::array<StorageCopy, 256> storage_copies{};
    uint64_t storage_copy_generation = 1;

    shader::RenderVertUniformBlock prev_vert_ublock;
    shader::RenderFragUniformBlock prev_frag_ublock;
    shader::RenderVertUniformBlockExtended curr_vert_ublock;
    shader::RenderFragUniformBlockExtended curr_frag_ublock;
    // they are in a ring, each command list binds them again
    bool info_blocks_stale = true;
    // DKState::queue_state_generation of the last draw
    uint64_t queue_state_generation = 0;

    // used to implement the visibility buffer
    std::map<Address, VisibilityBuffer> visibility_buffers;
    VisibilityBuffer *current_visibility_buffer = nullptr;
    std::vector<VisibilityQuery> visibility_queries;
    bool is_in_query = false;
    int current_query_idx = -1;
    bool is_query_op_increment = false;

    DKRenderTarget *render_target = nullptr;
    DkViewport viewport{};
    bool viewport_flip_y = false;
    DkScissor scissor{};
    bool viewport_dirty = true;
    bool scissor_dirty = true;
    bool stencil_dirty = true;
    bool depth_bias_dirty = true;
    bool line_width_dirty = true;
    bool line_viewport_offset = false;

    // Scale applied to the preserved guest viewport and region clip per scene.
    float surface_downscale = 1.0f;
    bool viewport_is_flat = true;
    float viewport_x_offset = 0.0f;
    float viewport_y_offset = 0.0f;
    float viewport_x_scale = 0.0f;
    float viewport_y_scale = 0.0f;
    SceGxmPrimitiveType last_primitive{};

    Image *current_color_image = nullptr;
    Image *current_ds_image = nullptr;
    DkImageFormat current_color_format = DkImageFormat_RGBA8_Unorm;
    // to read the color target from the fragment shader
    uint32_t current_color_slot = BLANK_IMAGE_SLOT;
    // the same with its halves as integers
    uint32_t current_raw_color_slot = BLANK_IMAGE_SLOT;
    bool raw_color_bound = false;
    uint32_t current_fb_width = 0;
    uint32_t current_fb_height = 0;

    bool is_recording = false;
    bool in_renderpass = false;
    bool in_maskupdate_pass = false;
    bool refresh_pipeline = true;
    bool is_first_scene_draw = false;
    // in the first pass of the scene
    bool clear_depth = false;
    bool clear_stencil = false;
    uint16_t initialized_macroblocks = 0;
    const struct Pipeline *current_pipeline = nullptr;

    // for draws that blend in their fragment program
    OverlapCutter overlap_cutter;

    // used for macroblock sync emulation
    uint16_t last_macroblock_x = ~0;
    uint16_t last_macroblock_y = ~0;
    bool ignore_macroblock = false;

    explicit DKContext(DKState &state, MemState &mem);
    ~DKContext() override;

    void start_recording();
    void start_render_pass(bool maskupdate = false);
    void stop_render_pass();
    void bind_targets();
    void begin_visibility_query();
    void end_visibility_query();
    void stop_recording(const SceGxmNotification &notif1, const SceGxmNotification &notif2, bool submit = true);

    // check (when the render target has macroblock set) if we are drawing to another block
    void check_for_macroblock_change(bool is_draw);
};

struct DKRenderTarget : public renderer::RenderTarget {
    DKState &state;
    uint16_t width;
    uint16_t height;
    // Original dimensions, restored before applying per-scene MSAA scaling.
    uint16_t base_width;
    uint16_t base_height;
    // used when the scene has no surface of its own
    Image color;
    Image depthstencil;
    Image mask;
    // false while the mask is known to accept every pixel
    bool mask_may_reject = true;
    // fill the mask with ones before the scene writes to it
    bool mask_clear_pending = false;
    bool mask_initialized = false;

    DKRenderTarget(DKState &state, const SceGxmRenderTargetParams &params);
    ~DKRenderTarget() override;
};

struct DKFragmentProgram : public renderer::FragmentProgram {
    bool blend_enable = false;
    DkBlendState blending{};
    uint32_t color_mask = DkColorMask_RGBA;
    uint64_t blending_hash = 0;
};

} // namespace renderer::deko3d
