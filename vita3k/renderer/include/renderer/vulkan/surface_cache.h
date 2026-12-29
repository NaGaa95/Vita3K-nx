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

#include <gxm/types.h>
#include <mem/ptr.h>
#include <renderer/gxm_types.h>
#include <util/containers.h>
#include <vkutil/objects.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

struct SwsContext;

namespace renderer::vulkan {

struct BufferSyncRequest;
struct PostSurfaceSyncRequest;
struct VKRenderTarget;
struct VKState;
struct Viewport;

// used for in-shader texture viewport
struct TextureViewport {
    std::pair<float, float> ratio = { 1.0f, 1.0f };
    std::pair<float, float> offset = { 0.0f, 0.0f };
};

enum struct SurfaceTiling {
    Linear,
    Swizzled,
    Tiled
};

struct SurfaceCacheInfo {
    vkutil::Image texture;
    SurfaceTiling tiling;
    // for d32s8 surfaces, this is the size of the depth part
    uint32_t total_bytes;
};

struct Framebuffer {
    // standard framebuffer, used most of the time
    vk::Framebuffer standard;
    // framebuffer used with shader interlock
    vk::Framebuffer shader_interlock;
    // base color image used by the framebuffer
    vkutil::Image *base_image;
    vk::Extent2D extent;
    vkutil::Image *raw_image = nullptr;
};

struct CastedTexture {
    vkutil::Image texture;
    // only used if an image to image copy is not possible
    vkutil::Buffer transition_buffer;
    vkutil::Image raw_copy_image;
    // R32_UINT output view for the reinterpret compute pass.
    vk::ImageView reinterpret_view = nullptr;
    // Opposite-gamma view sharing the same bytes.
    vk::ImageView alt_gamma_view = nullptr;
    uint64_t scene_timestamp = 0;
    uint32_t cropped_x = 0;
    uint32_t cropped_y = 0;
    uint32_t cropped_width = 0;
    uint32_t cropped_height = 0;
    SceGxmColorBaseFormat format;
    vk::ComponentMapping swizzle;
    uint32_t mip_levels = 1;
    vk::ImageView mip_view = nullptr;
};

#ifdef VITA3K_IDENTITY_MEMORY
struct SurfaceWriteWatch {
    std::atomic<uint64_t> active_generation{ 0 };
    std::atomic<uint64_t> lifted_generation{ 0 };
    std::atomic<uint64_t> written_generation{ 0 };
};
#endif

struct ColorSurfaceCacheInfo : public SurfaceCacheInfo {
    uint16_t width;
    uint16_t height;
    uint16_t original_width;
    uint16_t original_height;
    uint32_t stride_bytes;
    uint64_t last_frame_rendered;
    // by a transfer
    uint64_t last_frame_cpu_written = 0;
    uint16_t rendered_w = 0;
    uint16_t rendered_h = 0;
    // The size the game last bound it at: a smaller re-bind at the same address
    // keeps this bigger entry, and write-back must not run past the bound surface.
    uint16_t bound_width = 0;
    uint16_t bound_height = 0;
    // The part its last write-back copied, the only one to copy on to guest memory and to convert.
    vk::Rect2D synced_rect;
    // Raised when the surface is destroyed, which drops the conversions still queued for it.
    uint32_t generation = 0;
    // Raised each time the surface is bound for rendering, so an older readback cannot
    // stamp its hash over a newer render.
    uint32_t sync_generation = 0;
    int32_t written_x0 = INT32_MAX;
    int32_t written_y0 = INT32_MAX;
    int32_t written_x1 = 0;
    int32_t written_y1 = 0;

    SceGxmColorBaseFormat format;
    // The format with the component order of the last scene, the image can have more components (get_image_format)
    SceGxmColorFormat guest_format;
    vk::ComponentMapping swizzle;

    Ptr<void> data;
    std::vector<CastedTexture> casted_textures;
    // use a unique_ptr for the following objects as they may not be used

    // same image with a different format or swizzle, one view for each of them
    struct AlternateView {
        vk::ImageView view;
        vk::Format format;
        vk::ComponentMapping mapping;
        uint32_t levels;
        bool sampled_only;
    };
    std::vector<AlternateView> alternate_views;
    // linear view used when the color surface is accessed as a storage image
    vk::ImageView storage_view = nullptr;
    // R32G32_UINT input view for the reinterpret compute pass.
    vk::ImageView reinterpret_store_view = nullptr;

    // sRGB attachment view of the UNORM image used for interlock storage access
    vk::ImageView gamma_view = nullptr;
    // upscaled surfaces are sampled through all their mip levels to keep the Vita filtering footprint
    uint32_t mip_levels = 1;
    vk::ImageView mip_view = nullptr;
    uint64_t written_scene = 0;
    uint64_t mipmap_scene = 0;

    // only used when upscaling is enabled, to downscale the image first
    std::unique_ptr<vkutil::Image> blit_image;

    // R16G16B16A16_UINT alias preserving F16 NaN payloads.
    std::unique_ptr<vkutil::Image> raw_image;
    // Blending makes the raw alias stale.
    bool content_is_blended = false;
    bool reinterpret_view_is_raw = false;
    // The cleared alias is unreadable until a scene writes it.
    bool raw_image_filled = false;
    // The guest selects words by view offset rather than texture coordinates.
    bool has_phase_view = false;

    // only used for 3-component rgb textures which can't be copied directly
    std::unique_ptr<vkutil::Buffer> copy_buffer;

    // pointer shared with the memory trap indicating if this surface sync is needed
    std::shared_ptr<bool> need_surface_sync;

    // pointer to decoder used for surface sync (if necessary)
    SwsContext *sws_context = nullptr;

    // do we need some CPU convert/unswizzling part for surface sync
    bool need_post_surface_sync = false;

    // only for double buffer, do we need to sync the two views?
    bool need_buffer_sync = false;

    bool gpu_read_sync_only = false;
    bool gpu_read_needs_barrier = false;

    // surface-sync-max-pixels: a GXM transfer or a GPU buffer read used this
    // surface's memory, so each scene end writes it back whole from now on.
    bool memory_read_seen = false;
    // A scene end wrote back only part of it, or none: its guest memory is
    // behind the GPU copy.
    bool writeback_partial = false;
    // The last perform_surface_sync copied only what small draws covered (a
    // surface-sync-max-pixels scene end).
    bool sync_rect_only = false;
    // surface-sync-max-pixels: the frame before which a scene end does not
    // write it back again (the game reads it now and then, not every frame).
    uint64_t next_partial_sync_frame = 0;

    std::shared_ptr<bool> dirty = std::make_shared<bool>(false);

#ifdef __SWITCH__
    // Horizon has no resumable page faults, so the write trap never raises
    // `dirty`. Compare a hash of what was synced out instead.
    uint64_t synced_hash = 0;
    uint64_t hash_checked_scene = 0;
    bool synced_hash_valid = false;
#endif
#ifdef VITA3K_IDENTITY_MEMORY
    std::shared_ptr<SurfaceWriteWatch> write_watch;
    uint64_t write_watch_gen = 0;
    uint64_t write_watch_id = 0;
    Address write_watch_start = 0;
    Address write_watch_end = 0;
    uint64_t last_write_watch_frame = 0;
    uint8_t consecutive_write_watch_hits = 0;
    bool write_watch_armed = false;
#endif

    ColorSurfaceCacheInfo() = default;
    ~ColorSurfaceCacheInfo();

    std::optional<BufferSyncRequest> get_synced_range();
};

// The depth or the stencil of an image, with the component order of a texture
struct DepthStencilView {
    vk::ImageView view;
    vk::ImageAspectFlags aspect;
    vk::ComponentMapping mapping;
};

struct DepthSurfaceView {
    vkutil::Image image;
    std::vector<DepthStencilView> views;
    // used so that we copy the depth stencil at most once per scene
    uint64_t scene_timestamp;
    uint32_t delta_col;
    uint32_t delta_row;
};

struct DepthStencilSurfaceCacheInfo : public SurfaceCacheInfo {
    SceGxmDepthStencilSurface surface;
    // dimensions of the depth buffer in memory
    int32_t memory_width;
    int32_t memory_height;
    // stride in samples
    uint32_t stride_samples;
    // samples in memory for each texel of the image
    uint32_t samples_per_texel_x = 1;
    uint32_t samples_per_texel_y = 1;

    bool depth_content_stored = true;
    Address last_scene_color_addr = 0;

    // used when reading from this depth stencil in a shader with texture viewport enabled
    std::vector<DepthStencilView> views;

    // used when texture viewport is not enabled
    std::vector<DepthSurfaceView> read_surfaces;

    std::unique_ptr<vkutil::Image> sample_rate_copy;
};

// result when looking in the surface cache for a texture
struct TextureLookupResult {
    vk::ImageView view;
    vkutil::ImageLayout layout;
    vk::Format format;
    bool has_mipmaps = false;
    bool is_typeless_cast = false;
    bool cast_phase_hi = false;
    bool is_raw_bits = false;
    bool is_cast_phase_view = false;
};

// a cubemap assembled from rendered color surfaces (and static guest faces where unrendered)
struct CubeSurfaceCacheInfo {
    vkutil::Image texture;
    Address base_address = 0;
    uint32_t original_width = 0;
    uint32_t original_height = 0;
    vk::Format storage_format = vk::Format::eUndefined;
    vk::Format sampled_format = vk::Format::eUndefined;
    vk::ComponentMapping swizzle = vkutil::default_comp_mapping;
    uint64_t last_used_scene = 0;
    std::array<ColorSurfaceCacheInfo *, 6> face_surface{};
    std::array<uint32_t, 6> face_generation{};
    std::array<uint64_t, 6> face_written_scene{};
    std::array<bool, 6> static_loaded{};
};

// result when trying to retrieve a surface from the surface cache
struct SurfaceRetrieveResult {
    vk::ImageView view;
    vkutil::Image *base_image;
    vkutil::Image *raw_image = nullptr;
    vk::ImageView storage_view = nullptr;
};

struct ReinterpretPushConstants {
    uint32_t out_width;
    uint32_t out_height;
    uint32_t scaled_store_w;
    uint32_t scaled_store_h;
    uint32_t ratio;
    uint32_t half_index;
    uint32_t interleave;
};

class VKSurfaceCache {
private:
    VKState &state;

    // only have 64 color surfaces and 64 depth surfaces allocated at most at a given time
    static constexpr uint32_t max_surfaces_allowed = 64;
    static constexpr uint32_t max_cube_surfaces = 8;

    std::vector<CubeSurfaceCacheInfo> cube_surfaces;

    std::map<Address, ColorSurfaceCacheInfo *> color_address_lookup;
    // last frame the surface of an address was drawn in, as games use the same memory for several surfaces
    std::unordered_map<Address, uint64_t> last_drawn_frames;

    // Fills a new image, in the transfer layout, with what the game wrote itself to the memory of the surface
    bool load_guest_content(const MemState &mem, ColorSurfaceCacheInfo &info, vk::CommandBuffer cmd_buffer);
#ifdef __SWITCH__
    bool check_synced_surface_dirty(const MemState &mem, ColorSurfaceCacheInfo &info, uint64_t scene_timestamp);
#endif
#ifdef VITA3K_IDENTITY_MEMORY
    bool write_watch_enabled = false;
    void arm_write_watch(MemState &mem, ColorSurfaceCacheInfo &info);
    bool consume_write_watch(ColorSurfaceCacheInfo &info);
    void disarm_write_watch(ColorSurfaceCacheInfo &info, MemState *mem = nullptr);
#endif

    std::map<Address, DepthStencilSurfaceCacheInfo *> depth_address_lookup;
    std::map<Address, DepthStencilSurfaceCacheInfo *> stencil_address_lookup;

    // structure allowing to set the lru surface with a good complexity
    lru::Queue<ColorSurfaceCacheInfo> color_surface_queue;
    lru::Queue<DepthStencilSurfaceCacheInfo> ds_surface_queue;

    std::map<std::pair<vk::ImageView, vk::ImageView>, Framebuffer> framebuffer_array;

    vkutil::Buffer transfer_readback;
    vkutil::Image transfer_native_image;
    std::vector<uint32_t> transfer_pixels;
    vk::Image transfer_source_image = nullptr;
    uint64_t transfer_source_scene = ~0ULL;
    Address transfer_source_address = 0;

    // held by the completion thread while it converts a surface, for the generations and the synced hash too
    std::mutex post_sync_mutex;
#ifdef __SWITCH__
    // on the completion thread, before the memory of a surface is written: false if the surface was destroyed since
    bool begin_write_back(ColorSurfaceCacheInfo &info, uint32_t generation);
    // and once the memory has everything the surface had
    void end_write_back(const MemState &mem, ColorSurfaceCacheInfo &info, uint32_t generation, uint32_t sync_generation);
#endif

    VKRenderTarget *target = nullptr;
    ColorSurfaceCacheInfo *last_written_surface = nullptr;
    DepthStencilSurfaceCacheInfo *pending_ds_scene = nullptr;
    bool pending_ds_scene_stores = false;

    // destroy all framebuffers using view as their color or depth-stencil
    void destroy_framebuffers(vk::ImageView view);

    void destroy_surface(ColorSurfaceCacheInfo &info);
    void create_raw_alias(ColorSurfaceCacheInfo &info);
    void destroy_surface(DepthStencilSurfaceCacheInfo &info);

    // Regroup typeless casts at native resolution before upscaling.
    vk::ShaderModule reinterpret_shader = nullptr;
    vk::DescriptorSetLayout reinterpret_desc_layout = nullptr;
    vk::PipelineLayout reinterpret_pipeline_layout = nullptr;
    vk::Pipeline reinterpret_pipeline = nullptr;
    vk::DescriptorPool reinterpret_desc_pool = nullptr;
    std::vector<vk::DescriptorSet> reinterpret_desc_sets;
    uint32_t reinterpret_desc_idx = 0;
    vk::Sampler reinterpret_sampler = nullptr;

    void ensure_reinterpret_pipeline();
    std::optional<bool> raw_cast_supported;

    bool submit_immediate_surface_sync(ColorSurfaceCacheInfo &surface);
    void update_rendered_extent(ColorSurfaceCacheInfo &surface);

    std::map<vk::Format, bool> mipmappable_formats;
    uint32_t get_surface_mip_levels(vk::Format format, uint32_t width, uint32_t height);
    void generate_mipmaps(vkutil::Image &image, uint32_t mip_levels);
    vk::ImageView retrieve_alternate_view(ColorSurfaceCacheInfo &info, vk::Format format, vk::ComponentMapping mapping, uint32_t levels, bool sampled_only);
    vk::ImageView retrieve_depth_stencil_view(vk::Image image, std::vector<DepthStencilView> &views, vk::ImageAspectFlags aspect, vk::ComponentMapping mapping);
    void set_stencil_address(DepthStencilSurfaceCacheInfo &info, Ptr<void> stencil_data);

public:
    void note_scene_draw_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1);

    // when creating a mutable image, can we pass as an argument
    // the possible format used for an image view to improve performance ?
    bool support_image_format_specifier = false;

    // can we protect mapped memory ?
    // On Windows this causes no issue, but according to my test
    // It only works with Nvidia drivers on Linux...
    bool can_mprotect_mapped_memory = true;

    explicit VKSurfaceCache(VKState &state);
    void cleanup();

    SurfaceRetrieveResult retrieve_color_surface_for_framebuffer(MemState &mem, SceGxmColorSurface *color);
    std::optional<TextureLookupResult> retrieve_color_surface_as_texture(const SceGxmTexture &texture, const SceGxmColorBaseFormat base_format, TextureViewport *texture_viewport, bool base_level_only, bool allow_raw_bits = false);
    std::optional<TextureLookupResult> retrieve_color_surface_as_cube_texture(const SceGxmTexture &texture, SceGxmColorBaseFormat base_format);

    SurfaceRetrieveResult retrieve_depth_stencil_for_framebuffer(SceGxmDepthStencilSurface *depth_stencil, const uint32_t width, const uint32_t height);
    bool begin_ds_scene_depth_check(const SceGxmDepthStencilSurface &depth_stencil, bool this_scene_stores, Address scene_color_addr);
    void resolve_ds_scene_end(bool scene_wrote_depth);
    bool try_transfer_depth_gpu(Address src_address, Address dst_address, uint32_t width, uint32_t height);
    const uint8_t *prepare_color_transfer(const SceGxmTransferImage &source, const SceGxmTransferImage &destination, SceGxmTransferColorKeyMode key_mode);

    bool color_surface_has_raw_alias(Address address) const {
        const auto it = color_address_lookup.find(address);
        return it != color_address_lookup.end() && it->second->raw_image != nullptr;
    }

    bool current_surface_raw_is_valid() const {
        return last_written_surface && last_written_surface->raw_image
            && last_written_surface->raw_image_filled && !last_written_surface->content_is_blended;
    }

    void mark_surface_written(Address address, bool raw_written) {
        const auto it = color_address_lookup.find(address);
        if (it != color_address_lookup.end() && it->second->raw_image && raw_written)
            it->second->raw_image_filled = true;
    }

    void mark_current_surface_blended() {
        if (last_written_surface)
            last_written_surface->content_is_blended = true;
    }

    std::optional<TextureLookupResult> retrieve_depth_stencil_as_texture(const SceGxmTexture &texture, TextureViewport *texture_viewport);

    Framebuffer &retrieve_framebuffer_handle(MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
        vk::RenderPass standard_render_pass, vk::RenderPass interlock_render_pass, vk::ImageView &color_view,
        vk::ImageView &color_storage_view, vk::ImageView &ds_view);

    // A transfer reads from the address: what scene ends left on the GPU of the surface there is written back first
    void store_transfer_source(Address source_address, uint32_t source_size);
    // Called when a transfer writes to address without going through its surface, if it has one
    void note_cpu_write(Address address);
    // The surface whose allocation contains [address, address + size), for a read that starts part
    // way into a render target rather than at its base.
    std::map<Address, ColorSurfaceCacheInfo *>::iterator find_color_surface_containing(Address address, uint32_t size);
    bool sync_surface_for_gpu_read(Address address, uint32_t size);
    bool last_written_surface_read_by_gpu() const {
        return last_written_surface && last_written_surface->gpu_read_needs_barrier;
    }
    // surface-sync-max-pixels diagnostics: a texture about to be uploaded from
    // guest memory; logs it once if it lies in a target scene ends leave partly
    // on the GPU.
    void note_texture_memory_read(const SceGxmTexture &texture);

    // If non-null, what it copied must still be brought to guest memory (VKState::push_surface_sync).
    // scene_end: the scene that drew the current color surface is ending
    // (surface-sync-max-pixels applies).
    ColorSurfaceCacheInfo *perform_surface_sync(bool scene_end = false);

    // Called after the render has been done
    void perform_post_surface_sync(const MemState &mem, const PostSurfaceSyncRequest &request);
#ifdef __SWITCH__
    void perform_buffer_surface_sync(const MemState &mem, const BufferSyncRequest &request, const uint8_t *source);
    void record_buffer_sync_hash(const MemState &mem, const BufferSyncRequest &request);
#endif

    // destroy all framebuffers associated with render_target
    // (meaning their color or depth-stencil surface is not backed by memory)
    void destroy_associated_framebuffers(const VKRenderTarget *render_target);

    // Return the image along with the viewport to be displayed on the screen
    // Viewport should already have its fields width and height filled
    vk::ImageView sourcing_color_surface_for_presentation(Ptr<const void> address, uint32_t pitch, Viewport &viewport);
    // For the log: why a displayed frame is not one of the color surfaces (the nearest ones).
    std::string describe_presentation_miss(Ptr<const void> address, uint32_t pitch) const;

    // Dump an rgba8 frame with the given properties to the returned vector
    // if this function fails, the vector will be empty
    std::vector<uint32_t> dump_frame(Ptr<const void> address, uint32_t width, uint32_t height, uint32_t pitch);

    void set_render_target(VKRenderTarget *new_target) {
        target = new_target;
    }

#ifdef VITA3K_IDENTITY_MEMORY
    void set_write_watch_enabled(bool enabled) {
        write_watch_enabled = enabled;
    }
#endif
};
} // namespace renderer::vulkan
