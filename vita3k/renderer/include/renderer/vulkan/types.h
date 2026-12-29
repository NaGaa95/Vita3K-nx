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
#include <array>
#include <deque>

#include <renderer/completion.h>
#include <renderer/overlap.h>
#include <renderer/texture_cache.h>
#include <renderer/texture/readback.h>
#include <renderer/types.h>
#include <shader/uniform_block.h>
#include <vkutil/objects.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <vulkan/vulkan.hpp>

struct MemState;

namespace renderer::vulkan {

struct VKContext;
struct VKState;
struct VKRenderTarget;

constexpr int MAX_FRAMES_RENDERING = 3;
constexpr int NB_TEXTURE_STAGING_BUFFERS = 16;

constexpr bool is_frame_timestamp_in_flight(const uint64_t frame_timestamp, const uint64_t current_frame_timestamp) {
    return frame_timestamp != ~uint64_t{ 0 }
        && frame_timestamp <= current_frame_timestamp
        && current_frame_timestamp - frame_timestamp < MAX_FRAMES_RENDERING;
}

struct TextureStagingBuffer {
    vkutil::Buffer buffer;
    uint32_t used_so_far = 0;
    bool is_coherent = false;
    // the last scene that used it
    const VKContext *context = nullptr;
    uint64_t scene_timestamp = ~0;
    uint64_t frame_timestamp = ~0;
    vk::Fence waiting_fence;
};

struct TextureCacheEntry {
    vkutil::Image texture;
    bool is_cube;
    uint16_t mip_count;
    uint32_t memory_needed;
};

struct VKTextureCache : public TextureCache {
    VKState &state;

    TextureStagingBuffer staging_buffers[NB_TEXTURE_STAGING_BUFFERS];
    uint32_t staging_idx = 0;
    uint64_t last_waited_scene = 0;
    uint64_t current_scene_timestamp;

    std::array<TextureCacheEntry, TextureCacheSize> textures;
    std::vector<vk::Sampler> samplers;

    TextureCacheEntry *current_texture = nullptr;
    const SceGxmTexture *gxm_texture = nullptr;
    vk::CommandBuffer cmd_buffer = nullptr;
    bool is_texture_transfer_ready = false;

    VKTextureCache(VKState &state);
    // Get a staging buffer with size bytes left after used_so_far for the current scene, wait for one if all are busy.
    // Its content is copied in the prerender command buffer.
    TextureStagingBuffer &take_staging_buffer(uint32_t size);
    void prepare_staging_buffer(bool is_configure = false);

    bool init(const bool hashless_texture_cache, const fs::path &texture_folder, const std::string_view game_id);
    void select(size_t index, const SceGxmTexture &texture) override;
    void configure_texture(const SceGxmTexture &texture) override;
    void upload_texture_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, uint32_t mip_index, const void *pixels, int face, uint32_t pixels_per_stride) override;
    void upload_done() override;

    void configure_sampler(size_t index, const SceGxmTexture &texture, bool no_linear, bool has_mipmaps) override;

    bool format_supports_sampled_image(vk::Format format);
    bool format_supports_linear_filter(vk::Format format);
    bool texture_supports_linear_filter() override;
    unordered_map_fast<uint32_t, bool> linear_filter_support_cache;
    unordered_map_fast<uint32_t, bool> sampled_image_support_cache;

    void import_configure_impl(SceGxmTextureBaseFormat base_format, uint32_t width, uint32_t height, bool is_srgb, uint16_t nb_components, uint16_t mipcount, bool swap_rb) override;

    vk::Sampler get_retrieved_sampler() const {
        return samplers[last_bound_sampler_index];
    }

    void cleanup();
};

struct FrameDescriptor {
    std::vector<vk::DescriptorSet> sets;
    int descriptors_idx = 0;
};

struct FrameObject {
    vk::CommandPool render_pool;
    // we need to have a specific prerender pool because prerender command buffer
    // can be reset if we use too many new textures at once
    vk::CommandPool prerender_pool;

    std::vector<vk::Fence> rendered_fences;
    // equals to state.frame_timestamp when the frame object is used
    uint64_t frame_timestamp;
    // where the completion queue was at the end of the frame, it may use the fences until then
    uint32_t completion_position = 0;

    // there are at most 16 different textures for a given stage
    // stage_descriptor[i] is the descriptor when using (i+1) textures
    FrameDescriptor vert_descriptors[16];
    FrameDescriptor frag_descriptors[16];

    // descriptor for the color surface
    FrameDescriptor color_descriptor;

    // destroy gpu objects MAX_FRAMES_RENDERING frames later to make sure they are no longer being used
    vkutil::DestroyQueue destroy_queue;

    // used by this frame, can be used again once it is done
    std::vector<vk::QueryPool> visibility_query_pools;
};

struct MappedMemoryBuffer {
    vk::DeviceMemory memory;
    vk::Buffer buffer;
};

struct ExternalBuffer {
    vk::DeviceMemory memory;
    void *extra;
};

#ifdef VITA3K_IDENTITY_MEMORY
// Double Buffer page state (renderer.cpp, BufferTrapping::access_buffer).
// Shared with the write-protection callbacks, which can outlive the mapping.
struct SwitchPageTracking {
    enum : uint8_t {
        Unknown, // not compared since it was last written: hash it
        Verifying, // protected, being compared
        Clean, // protected and matching the Vulkan copy: skip it
        Written, // the CPU wrote it since (a protection fault)
        Hot, // written again and again: hashed per scene, never protected
    };
    explicit SwitchPageTracking(uint32_t count)
        : state(std::make_unique<std::atomic<uint8_t>[]>(count))
        , writes(std::make_unique<uint8_t[]>(count))
        , page_count(count) {}
    std::unique_ptr<std::atomic<uint8_t>[]> state;
    std::unique_ptr<uint8_t[]> writes; // render thread only: times protected and written
    uint32_t page_count;
};
#endif

struct MappedMemory {
    Address address;
    std::variant<ExternalBuffer, vkutil::Buffer> buffer_impl;
    vk::Buffer buffer;
    uint32_t size;
    vk::DeviceAddress buffer_address;
    // Byte offset of the guest-visible start inside buffer. Page-table mappings
    // may have to move forward within a VMA allocation to obtain 4 KiB host
    // alignment; Vulkan vertex/index/transfer bindings need the same offset as
    // buffer-device-address users.
    uint32_t buffer_offset = 0;
#ifdef __SWITCH__
    // Horizon cannot write-protect guest RAM and resume from a fault, so the
    // desktop Double Buffer dirty tracker cannot run. Keep lightweight hashes
    // of guest blocks instead. A valid hash describes the CPU bytes last copied
    // to the Vulkan buffer; GPU writes deliberately do not change it.
    std::vector<uint64_t> cpu_block_hashes;
    std::vector<uint64_t> cpu_block_hash_valid;
    // TextureCache::hash_generation when each block was last checked. The guest
    // has written all that the draws of a generation read before it starts, so
    // a block needs only one check in it.
    std::vector<uint32_t> cpu_block_generation;
    // BufferTrapping::change_count when each block was last found changed.
    std::vector<uint32_t> cpu_block_change;
    // Blocks [checked_begin, checked_end) were all checked in checked_generation:
    // draws that share a large buffer skip it at once.
    uint32_t checked_generation = 0;
    uint32_t checked_begin = 0;
    uint32_t checked_end = 0;
#endif
#ifdef VITA3K_IDENTITY_MEMORY
    std::shared_ptr<SwitchPageTracking> page_tracking;
#endif
};

enum struct BufferType {
    Storage,
    Vertex,
    Index16,
    Index32
};

struct TrappedBuffer {
    uint32_t size = 0;
    // used by the index buffer to keep the max index
    uint32_t extra = ~0U;
    // no need for it to be atomic
    bool dirty = false;
    uint8_t *mapped_location = nullptr;
#ifdef __SWITCH__
    // BufferTrapping::change_count when extra was last known to be right
    uint32_t change_count = 0;
#endif

    TrappedBuffer() = default;
};

// structure to track which buffer were trapped and if they have been modified
// this is used for: storage buffers, index buffers and vertex buffers
// What a buffer access is for (Switch Double Buffer): vertex accesses keep no
// per-address entry.
enum class BufferUse {
    Index,
    Vertex,
    Uniform,
    // A surface that is about to be copied there
    Surface,
};

struct BufferTrapping {
    std::map<Address, TrappedBuffer> trapped_buffers;
#ifdef __SWITCH__
    // Switch Double Buffer: an entry per index buffer address (for its cached
    // maximum index); vertex and uniform ranges need none. Dropped between
    // frames once large (new_frame).
    std::unordered_map<Address, TrappedBuffer> switch_entries;
#endif
    // Used when no buffer trapping is applied
    TrappedBuffer temp_buffer;
#ifdef __SWITCH__
    // goes up with each check that finds a change
    uint32_t change_count = 0;
#endif
#ifdef VITA3K_IDENTITY_MEMORY
    // For the performance log: bytes compared on rewritten pages (vertex and
    // index data / other) and compared while protecting, and pages protected.
    uint64_t hashed_hot_vertex_bytes = 0;
    uint64_t hashed_hot_other_bytes = 0;
    uint64_t hashed_verify_bytes = 0;
    uint32_t protected_pages = 0;
#endif
#ifdef __SWITCH__
    // Config switches (VKState::late_init): write-protect unchanged pages
    // instead of comparing them, and clean uploads in batches.
    bool page_protection = true;
    bool batched_clean = true;
    // Uploads to the Vulkan copies since the last queue submission: CPU cache
    // lines to clean before the GPU reads them, in one call per merged range
    // (a 32-bit program cleans the cache through the kernel). The render
    // thread's own (new_frame sets it): it makes the uploads and the
    // submissions after them; other threads clean at once.
    std::thread::id render_thread;
    std::vector<std::pair<uintptr_t, uint32_t>> pending_clean;
    void queue_clean(const void *address, uint32_t size);
    void clean_pending();
#endif

    VKState &state;

    BufferTrapping(VKState &state);
    // A clean trap reuses every byte and the cached maximum index. A write to
    // just the first or last partial page must invalidate both.
    TrappedBuffer *access_buffer(Address addr, uint32_t size, MemState &mem, bool always_trap = false, bool cover_everything = true, BufferUse use = BufferUse::Index);
    void remove_range(Address start, Address end);
};

// Use vulkan queries to implement visibility buffer
struct VisibilityBuffer {
    Address address;
    vk::Buffer gpu_buffer;
    uint64_t buffer_offset;
    uint32_t size;
    // the last scene that wrote each entry
    std::vector<uint64_t> result_scenes;
};

constexpr uint32_t VISIBILITY_POOL_SIZE = 256;
// most memory the queries of one scene can take to be resolved
constexpr uint32_t VISIBILITY_MAX_RANGE = KiB(500);

struct VisibilityQuery {
    VisibilityBuffer *buffer;
    uint32_t index;
    bool increment;
};

struct ColorSurfaceCacheInfo;

struct PostSurfaceSyncRequest {
    explicit PostSurfaceSyncRequest(ColorSurfaceCacheInfo &surface);

    ColorSurfaceCacheInfo *cache_info;
    // the surface can be destroyed or bound again before the conversion
    uint32_t generation;
    // Raised on each render bind so an older readback cannot stamp its hash over a newer render.
    uint32_t sync_generation;
    // the component order can be another one by then too
    SceGxmColorFormat format;
    vk::Rect2D rect;
    // what it copied is a part that a surface-sync-max-pixels scene end picked
    bool partial;
};

// only used with the DoubleBuffer Method
// copy the range [location, location+size] from the GPU buffer to the CPU buffer
struct BufferSyncRequest {
    Address location;
    uint32_t size;
    renderer::texture::ReadbackRows rows;
    ColorSurfaceCacheInfo *cache_info = nullptr;
    uint32_t generation = 0;
    uint32_t sync_generation = 0;
    bool partial = false;
};

struct VKContext : public renderer::Context {
    // GXM Context Info
    VKState &state;

    MemState &mem;

    uint64_t scene_timestamp = 1;
    // Unlike scene_timestamp, recording splits do not advance the logical GXM scene.
    uint64_t gxm_scene_id = 0;
    std::vector<vk::CommandBuffer> cmdbuffers_to_submit = {};

    bool scene_wrote_depth = false;
    bool scene_has_unsynced_color_draw = false;
    int32_t draw_rect_x0 = INT32_MAX;
    int32_t draw_rect_y0 = INT32_MAX;
    int32_t draw_rect_x1 = 0;
    int32_t draw_rect_y1 = 0;
    // The same for this scene's draws of at most surface_sync_max_pixels
    // (render resolution): what a scene end writes back in that mode.
    int32_t small_draw_x0 = INT32_MAX;
    int32_t small_draw_y0 = INT32_MAX;
    int32_t small_draw_x1 = 0;
    int32_t small_draw_y1 = 0;

    vkutil::HostRingBuffer vertex_stream_ring_buffer;
    vkutil::HostRingBuffer index_stream_ring_buffer;
    vkutil::HostRingBuffer vertex_uniform_stream_ring_buffer;
    vkutil::HostRingBuffer fragment_uniform_stream_ring_buffer;
    vkutil::HostRingBuffer vertex_info_uniform_buffer;
    vkutil::HostRingBuffer fragment_info_uniform_buffer;
    vkutil::HostRingBuffer visibility_ring_buffer;
#ifdef __SWITCH__
    // copies of the uniform buffers that are not imported, as the game writes them again before the GPU reads them
    vkutil::HostRingBuffer uniform_copy_ring_buffer;
    vk::DeviceAddress uniform_copies_address = 0;
    // the last copies, as draws often share a buffer
    struct UniformCopy {
        Address address = 0;
        uint32_t size = 0;
        uint64_t scene_timestamp = 0;
        uint64_t hash_generation = 0;
        vk::DeviceAddress copy = 0;
    };
    std::array<UniformCopy, 64> uniform_copies{};
    // ranges the programs store to, which only the GPU has
    std::vector<std::pair<uint64_t, uint64_t>> stored_ranges;
    static constexpr size_t RING_COUNT = 8;
#else
    static constexpr size_t RING_COUNT = 7;
#endif

    // uniform buffers of the next draw, and the block its registers are loaded from
    struct DrawUniforms {
        struct Buffer {
            Address address = 0;
            uint32_t size = 0;
        };
        std::array<Buffer, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> buffers{};
        uint32_t set_buffers = 0;
        // in the memory of a surface
        uint32_t surface_buffers = 0;

        // the last block, as consecutive draws often share it
        bool in_block = false;
        uint32_t block_offset = 0;
        Sha256Hash block_program{};
        std::array<Address, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> block_addresses{};
        uint64_t scene_timestamp = 0;
        uint64_t hash_generation = 0;
    };
    DrawUniforms vertex_uniforms;
    DrawUniforms fragment_uniforms;

    // The last lookups of textures that are not surfaces, as draws often share them. One is
    // valid until the scene, the guest memory or its binding changes.
    struct BoundTexture {
        std::array<uint32_t, 4> descriptor{};
        uint64_t scene_timestamp = 0;
        uint64_t hash_generation = 0;
        TextureCache::Binding binding;
        vk::ImageView view;
        vk::Sampler sampler;
        vkutil::ImageLayout layout{};
        vk::Format format{};
        // of the texture, for the shaders
        SceGxmTextureFormat hint{};
    };
    std::array<BoundTexture, 512> bound_textures;

    vk::DescriptorImageInfo vertex_textures[SCE_GXM_MAX_TEXTURE_UNITS] = {};
    vk::DescriptorImageInfo fragment_textures[SCE_GXM_MAX_TEXTURE_UNITS] = {};

    bool vertex_uniform_storage_allocated = false;
    bool fragment_uniform_storage_allocated = false;

    vk::Buffer vertex_stream_buffers[SCE_GXM_MAX_VERTEX_STREAMS];
    vk::DeviceSize vertex_stream_offsets[SCE_GXM_MAX_VERTEX_STREAMS] = {};

    shader::RenderVertUniformBlock prev_vert_ublock;
    shader::RenderFragUniformBlock prev_frag_ublock;

    shader::RenderVertUniformBlockExtended curr_vert_ublock;
    shader::RenderFragUniformBlockExtended curr_frag_ublock;

    // scratch memory to contain the constructed render info uniform before copying it
    // indices rebased on the draw's smallest index before being copied (draw, copy path)
    std::vector<uint8_t> rebased_indices;
    // for draws that blend in their fragment program
    OverlapCutter overlap_cutter;

    // RPCS3-style ring tracking: the heads of the rings at each submission, released once
    // its fence has signaled so that the rings never overwrite data the GPU has not read yet
    struct PendingSubmission {
        vk::Fence fence;
        std::array<uint64_t, RING_COUNT> heads;
    };
    std::deque<PendingSubmission> pending_submissions;
    // the info uniform blocks are reused while they do not change, but a block a submission uses must be
    // allocated after the head the previous submission recorded, or its completion would release it
    bool info_blocks_stale = true;
    // releases the pending submissions whose fences are about to be reset
    void release_completed_submissions(const std::vector<vk::Fence> &fences);
    std::array<vkutil::RingBuffer *, RING_COUNT> rings() {
        return { &vertex_stream_ring_buffer, &index_stream_ring_buffer, &vertex_uniform_stream_ring_buffer,
            &fragment_uniform_stream_ring_buffer, &vertex_info_uniform_buffer, &fragment_info_uniform_buffer, &visibility_ring_buffer,
#ifdef __SWITCH__
            &uniform_copy_ring_buffer
#endif
        };
    }
    std::array<uint64_t, RING_COUNT> ring_heads() {
        std::array<uint64_t, RING_COUNT> heads;
        const auto all = rings();
        for (size_t i = 0; i < all.size(); i++)
            heads[i] = all[i]->get_head();
        return heads;
    }
    void release_rings(const std::array<uint64_t, RING_COUNT> &heads) {
        const auto all = rings();
        for (size_t i = 0; i < all.size(); i++)
            all[i]->release_until(heads[i]);
    }
    // waits for the oldest pending submission and releases its ring data; false if none is pending
    bool wait_oldest_submission();
    uint8_t shader_info_temp[std::max(shader::RenderVertUniformBlockExtended::get_max_size(), shader::RenderFragUniformBlockExtended::get_max_size())];

    // used to implement the Visibility Buffer
    std::map<Address, VisibilityBuffer> visibility_buffers;
    VisibilityBuffer *current_visibility_buffer = nullptr;
    std::vector<VisibilityQuery> visibility_queries;
    std::vector<vk::QueryPool> visibility_query_pools;
    std::vector<BufferSyncRequest> visibility_sync_ranges;
    // scratch memory of resolve_visibility_queries
    std::vector<uint32_t> visibility_order;
    std::vector<vk::BufferCopy> visibility_copies;
    vk::ShaderModule visibility_shader;
    vk::DescriptorSetLayout visibility_descriptor_layout;
    vk::DescriptorPool visibility_descriptor_pool;
    vk::DescriptorSet visibility_descriptor;
    vk::PipelineLayout visibility_pipeline_layout;
    vk::Pipeline visibility_pipeline;
    bool is_in_query = false;
    int current_query_idx = -1;
    bool is_query_op_increment = false;

    // descriptor pool for dynamic uniforms (allocated once for the whole game)
    vk::DescriptorPool global_descriptor_pool;
    // we will use this descriptor set for all the draws
    vk::DescriptorSet global_set;
    // descriptor set when using 0 textures
    vk::DescriptorSet empty_set;

    // descriptor set used to store the mask and the color attachment
    vk::DescriptorSet rendertarget_set;

    uint16_t last_vert_texture_count = ~0;
    vk::DescriptorSet last_vert_texture_descriptor;
    uint16_t last_frag_texture_count = ~0;
    vk::DescriptorSet last_frag_texture_descriptor;

    VKRenderTarget *render_target = nullptr;
    vk::Viewport viewport;
    // How many times larger than viewport, around its center, the viewport set is (see get_host_guard_band)
    float viewport_growth = 1.0f;
    vk::Rect2D scissor;
    // The scissor set, which is scissor or what the guard band leaves of it (see get_guard_band_pixels)
    vk::Rect2D scissor_set;

#ifdef __SWITCH__
    // GPU time per frame for the performance log: a start and an end timestamp
    // around each recording (prerender + render command buffers), up to
    // GPU_TIMER_RECORDINGS per frame, per frame slot; read back once the
    // slot's frame has finished (new_frame).
    static constexpr uint32_t GPU_TIMER_RECORDINGS = 64;
    vk::QueryPool gpu_timer_pool;
    double gpu_timer_period_ns = 0.0;
    uint32_t gpu_timer_used[MAX_FRAMES_RENDERING] = {};
    // Each recording's render target: (width / 8) << 8 | height / 8.
    uint16_t gpu_timer_target[MAX_FRAMES_RENDERING][GPU_TIMER_RECORDINGS] = {};
    int gpu_timer_query = -1;
#endif

    // Scale applied to the preserved guest viewport and region clip per scene.
    float surface_downscale = 1.0f;
    bool viewport_is_flat = true;
    bool line_viewport_offset = false;
    float viewport_x_offset = 0.0f;
    float viewport_y_offset = 0.0f;
    float viewport_x_scale = 0.0f;
    float viewport_y_scale = 0.0f;
    SceGxmPrimitiveType last_primitive;

    vk::RenderPass current_render_pass;
    vk::RenderPass initial_render_pass;
    vk::RenderPass current_shader_interlock_pass = nullptr;
    vk::Pipeline current_pipeline;

    vk::Framebuffer current_framebuffer;
    vk::Extent2D current_framebuffer_extent;
    vk::Framebuffer current_shader_interlock_framebuffer = nullptr;
    // we need the format or image for some cases
    vkutil::Image *current_color_base_image;
    vk::Format current_color_format;
    vk::ImageView current_color_view;
    vk::ImageView current_color_storage_view;
    vk::ImageView current_color_raw_view;
    vk::ImageView current_ds_view;

    bool is_recording = false;
    bool in_renderpass = false;
    bool in_maskupdate_pass = false;
    bool refresh_pipeline = false;
    bool is_first_scene_draw = false;
    vk::ImageAspectFlags initial_depth_stencil_clear;
    uint16_t initialized_macroblocks = 0;
    // command buffer used to record the current scene
    vk::CommandBuffer render_cmd{};
    // command buffer used for commands that need to be executed before render_cmd (mostly because they can't be done during a render pass)
    vk::CommandBuffer prerender_cmd{};
    // next fence to be used to wait for the current scene
    vk::Fence next_fence{};
    VKRenderTarget *cmd_target = nullptr;

    // used for macroblock sync emulation
    uint16_t last_macroblock_x = ~0;
    uint16_t last_macroblock_y = ~0;
    // special case where we can't determine the current macroblock
    bool ignore_macroblock = false;

    // used if necessary to restart easily the render pass
    vk::RenderPassBeginInfo curr_renderpass_info;
    // only useful if shader interlock is enabled, to know if we need to transition
    bool last_draw_was_framebuffer_fetch;

    explicit VKContext(VKState &state, MemState &mem);
    // TODO: properly destroy the context
    ~VKContext() override;

    void start_recording(bool first_in_scene = false);
    void start_render_pass(bool create_descriptor_set = true, bool maskupdate = false);
    void stop_render_pass();
    void begin_visibility_query();
    void end_visibility_query();
    void create_visibility_pipeline();
    void resolve_visibility_queries();
    // clear the mask of the scene, outside of a render pass
    void clear_mask();
    // Ends the command buffers and submits them. What the guest reads of the scene is copied for it then.
    void stop_recording(bool submit = true);

    // check (when the render target has macroblock set) if we are drawing to another block
    void check_for_macroblock_change(bool is_draw);
};

struct VKRenderTarget : public renderer::RenderTarget {
    vk::Device device;
    VKState &state;
    uint16_t width;
    uint16_t height;
    // Original dimensions, restored before applying per-scene MSAA scaling.
    uint16_t base_width;
    uint16_t base_height;
    vkutil::Image color;
    vkutil::Image depthstencil;
    vkutil::Image mask;
    vk::Framebuffer mask_framebuffer;
    // false while the mask of the scene is known to accept every pixel, it is not read then
    bool mask_may_reject = true;
    // the mask is cleared with this value before it is first used by the scene
    bool mask_clear_pending = false;
    float mask_initial_value = 1.0f;

    uint64_t last_used_frame = 0;

    // sync objects
    std::vector<vk::Fence> fences;
    // the current fence we're at
    int fence_idx = 0;

    std::array<std::vector<vk::CommandBuffer>, MAX_FRAMES_RENDERING> cmd_buffers;
    // command buffers used for the pre-render, can be reset
    std::array<std::vector<vk::CommandBuffer>, MAX_FRAMES_RENDERING> pre_cmd_buffers;
    // the command buffer index we're at in a frame
    int cmd_buffer_idx = 0;

    VKRenderTarget(VKState &state, const SceGxmRenderTargetParams &params);
    ~VKRenderTarget() override;

    // The color image is only used by the scenes without a color surface and the mask by the scenes using it,
    // so they are only created once needed.
    // Both must be called while recording, outside of a render pass.
    void ensure_color(vk::CommandBuffer cmd_buffer);
    void ensure_mask();
};

struct VKFragmentProgram : public renderer::FragmentProgram {
    vk::PipelineColorBlendAttachmentState blending;
    uint64_t blending_hash;
    // the iterators it reads, numbered as in varying_location_mask
    uint32_t read_location_mask = 0;
};
} // namespace renderer::vulkan
