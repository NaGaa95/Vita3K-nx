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

#include <renderer/completion.h>
#include <renderer/deko3d/types.h>

#include <gxm/types.h>
#include <mem/ptr.h>
#include <renderer/gxm_types.h>
#include <util/containers.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace renderer::deko3d {

struct DKRenderTarget;
struct DKState;

// the shown part of an image
struct Viewport {
    uint32_t offset_x;
    uint32_t offset_y;
    uint32_t width;
    uint32_t height;
    uint32_t texture_width;
    uint32_t texture_height;
};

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
    Image texture;
    SurfaceTiling tiling;
    // for d32s8 surfaces, this is the size of the depth part
    uint32_t total_bytes;
};

// a part of a surface read with another size, position or format
struct CastedTexture {
    Image texture;
    // holds the words before they are resized
    Image raw_copy_image;
    uint64_t scene_timestamp = 0;
    // written_scene of the surface in the copy, 0 if the surface was drawn to after it
    uint64_t written_scene = 0;
    uint32_t cropped_x = 0;
    uint32_t cropped_y = 0;
    uint32_t cropped_width = 0;
    uint32_t cropped_height = 0;
    SceGxmColorBaseFormat format;
    Swizzle swizzle = rgba_mapping;
    // one half of the texels, at the size of the surface
    bool is_word_copy = false;
    // view with the opposite gamma, BLANK_IMAGE_SLOT if there is none
    uint32_t alt_gamma_slot = BLANK_IMAGE_SLOT;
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
    // Size of the last bind. A smaller surface at the same address keeps this entry, but is not written back past its size.
    uint16_t bound_width = 0;
    uint16_t bound_height = 0;
    // part copied by the last write-back
    DkScissor synced_rect{};
    // raised when the surface is destroyed, to drop its queued conversions
    uint32_t generation = 0;
    // raised when the surface is bound again, to avoid recording stale synced_hash
    uint32_t sync_generation = 0;
    int32_t written_x0 = INT32_MAX;
    int32_t written_y0 = INT32_MAX;
    int32_t written_x1 = 0;
    int32_t written_y1 = 0;

    SceGxmColorBaseFormat format;
    // The format with the component order of the last scene, the image can have more components (get_image_format)
    SceGxmColorFormat guest_format;
    Swizzle swizzle;

    Ptr<void> data;
    std::vector<CastedTexture> casted_textures;

    struct AlternateView {
        uint32_t slot;
        DkImageFormat format;
        Swizzle mapping;
    };
    std::vector<AlternateView> alternate_views;

    uint64_t written_scene = 0;

    // only used when upscaling is enabled, to downscale the image first
    Image blit_image;

    // linear copy kept on the GPU for shaders reading this surface as a storage buffer
    Block gpu_read_buffer{};
    uint64_t gpu_read_scene = 0;
    uint64_t gpu_read_draw = 0;

    // always set for linear surfaces, as guest reads cannot be trapped
    bool need_surface_sync = false;
    // do we need some CPU convert/unswizzling part for surface sync
    bool need_post_surface_sync = false;
    // With surface_sync_max_pixels, a transfer read its memory: each scene end writes it back whole from now on.
    bool memory_read_seen = false;
    // a scene end wrote back only a part of it, or nothing
    bool writeback_partial = false;
    // the last write-back copied what small draws covered
    bool sync_rect_only = false;
    // until this frame, scene ends do not write it back again
    uint64_t next_partial_sync_frame = 0;
    // the game read the second word of its texels through an offset view
    bool has_phase_view = false;
    // the game reads this F16F16F16F16 surface with another format: its halves are drawn bit for bit
    bool raw_bits = false;

    // the game wrote to its memory since it was rendered, found with a hash of what was written back
    bool dirty = false;
    uint64_t synced_hash = 0;
    uint64_t hash_checked_scene = 0;
    bool synced_hash_valid = false;

    // last known guest memory of a small surface, empty if unknown
    std::vector<uint8_t> guest_content;
    uint64_t guest_content_frame = 0;

#ifdef VITA3K_IDENTITY_MEMORY
    std::shared_ptr<SurfaceWriteWatch> write_watch;
    uint64_t write_watch_gen = 0;
    uint64_t write_watch_id = 0;
    Address write_watch_start = 0;
    Address write_watch_end = 0;
    uint64_t last_write_watch_frame = 0;
    uint8_t consecutive_write_watch_hits = 0;
    bool write_watch_armed = false;
    bool write_watch_covers_all = false;
#endif
};

// What the completion thread needs of a surface to write it back, as the render thread goes on with the surface meanwhile
struct SyncedSurface {
    Ptr<void> data;
    uint32_t total_bytes;
    uint32_t stride_bytes;
    uint16_t width;
    uint16_t height;
    // with the component order it was copied with
    SceGxmColorFormat format;
    DkImageFormat image_format;
};

// What a copy of the image of a surface holds
HostPixels get_host_pixels(SceGxmColorFormat format, DkImageFormat image_format);

// The depth or the stencil of an image, with the component order of a texture
struct DepthStencilView {
    uint32_t slot;
    DkDsSource source;
    Swizzle mapping;
};

struct DepthSurfaceView {
    Image image;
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

    // used when reading from the whole surface in a shader
    std::vector<DepthStencilView> views;

    // used when texture viewport is not enabled
    std::vector<DepthSurfaceView> read_surfaces;
};

// a cubemap assembled from rendered color surfaces (and static guest faces where unrendered)
struct CubeSurfaceCacheInfo {
    Image texture;
    Address base_address = 0;
    uint32_t original_width = 0;
    uint32_t original_height = 0;
    DkImageFormat storage_format = DkImageFormat_None;
    DkImageFormat sampled_format = DkImageFormat_None;
    Swizzle swizzle = rgba_mapping;
    uint64_t last_used_scene = 0;
    std::array<ColorSurfaceCacheInfo *, 6> face_surface{};
    std::array<uint32_t, 6> face_generation{};
    std::array<uint64_t, 6> face_written_scene{};
    std::array<bool, 6> static_loaded{};
};

// result when looking in the surface cache for a texture
struct TextureLookupResult {
    uint32_t slot;
    DkImageFormat format;
    bool has_mipmaps = false;
    bool is_typeless_cast = false;
    bool cast_phase_hi = false;
    bool is_raw_bits = false;
    bool is_cast_phase_view = false;
};

// result when trying to retrieve a surface from the surface cache
struct SurfaceRetrieveResult {
    Image *image = nullptr;
    // linear or sRGB
    DkImageFormat format = DkImageFormat_None;
    // to read the surface from the fragment shader
    uint32_t slot = BLANK_IMAGE_SLOT;
    // the same with its halves as integers
    uint32_t raw_slot = BLANK_IMAGE_SLOT;
};

class DKSurfaceCache {
private:
    DKState &state;

    // only have 64 large color surfaces and 64 depth surfaces allocated at most at a given time
    static constexpr uint32_t max_surfaces_allowed = 64;
    // Small color surfaces are often textures that a game draws once and samples much later: Plants vs. Zombies has its
    // icons there, ModNation Racers more than 150 parts of a track.
    static constexpr uint32_t max_small_surfaces = 256;
    static constexpr uint32_t max_cube_surfaces = 8;

    std::vector<CubeSurfaceCacheInfo> cube_surfaces;

    // surfaces whose second word is read, as they are often made again
    std::map<Address, SceGxmColorBaseFormat> phase_view_surfaces;

    void copy_word(ColorSurfaceCacheInfo &info, const Image &destination, uint32_t word);

    // The rows of a typeless copy go through it. The GPU makes these copies one after the other, so they share it.
    Block typeless_buffer;
    bool reserve_typeless_buffer(uint32_t size);

    std::map<Address, ColorSurfaceCacheInfo *> color_address_lookup;

    // last frame the surface of an address was drawn in, as games use the same memory for several surfaces
    std::unordered_map<Address, uint64_t> last_drawn_frames;

    std::map<Address, DepthStencilSurfaceCacheInfo *> depth_address_lookup;
    std::map<Address, DepthStencilSurfaceCacheInfo *> stencil_address_lookup;

    // structure allowing to set the lru surface with a good complexity
    lru::Queue<ColorSurfaceCacheInfo> color_surface_queue;
    lru::Queue<DepthStencilSurfaceCacheInfo> ds_surface_queue;

    // surface read back for a transfer
    std::vector<uint32_t> transfer_pixels;
    const Image *transfer_source_image = nullptr;
    uint64_t transfer_source_scene = ~0ULL;
    Address transfer_source_address = 0;

    // for the generations and the synced hash of the surfaces
    std::mutex post_sync_mutex;

    DKRenderTarget *target = nullptr;
    ColorSurfaceCacheInfo *last_written_surface = nullptr;
    DepthStencilSurfaceCacheInfo *pending_ds_scene = nullptr;
    bool pending_ds_scene_stores = false;

    void destroy_surface(ColorSurfaceCacheInfo &info);
    void destroy_surface(DepthStencilSurfaceCacheInfo &info);
    // once the GPU is done with what was recorded
    void release_slot(uint32_t slot);
    // before the scene
    void clear_color_image(const Image &image);
    void clear_depth_stencil_image(const Image &image);
    void set_stencil_address(DepthStencilSurfaceCacheInfo &info, Ptr<void> stencil_data);
    uint32_t retrieve_depth_stencil_view(const Image &image, std::vector<DepthStencilView> &views, DkDsSource source, const Swizzle &mapping);

    // Shows what the game wrote itself to the memory of a surface: copies a part of it to the image, before the scene
    bool load_guest_content(const MemState &mem, ColorSurfaceCacheInfo &info, DkScissor region);
    // looks for new guest writes in a small surface that is not drawn every frame
    bool update_guest_content(const MemState &mem, ColorSurfaceCacheInfo &info, bool watch_triggered = false);
    // compares guest memory against the last synced hash
    bool check_synced_surface_dirty(const MemState &mem, ColorSurfaceCacheInfo &info, uint64_t scene_timestamp);
#ifdef VITA3K_IDENTITY_MEMORY
    bool write_watch_enabled = false;
    void arm_write_watch(MemState &mem, ColorSurfaceCacheInfo &info);
    bool consume_write_watch(ColorSurfaceCacheInfo &info);
    void disarm_write_watch(ColorSurfaceCacheInfo &info, MemState *mem = nullptr);
#endif

    // On the completion thread, before it writes to the memory of a surface: empty if the surface was destroyed since
    std::optional<SyncedSurface> begin_write_back(ColorSurfaceCacheInfo &info, uint32_t generation, SceGxmColorFormat format);
    // and once the memory has everything the surface had
    void end_write_back(const MemState &mem, ColorSurfaceCacheInfo &info, uint32_t generation, uint32_t sync_generation, const SyncedSurface &surface);

    // the image of the render target, for a scene without a color surface
    SurfaceRetrieveResult get_target_color();

    void update_rendered_extent(ColorSurfaceCacheInfo &surface);
    uint32_t retrieve_alternate_view(ColorSurfaceCacheInfo &info, DkImageFormat format, const Swizzle &mapping);
    // submits and waits for the copied bytes
    bool read_back_now(const uint8_t *bytes, uint32_t size);

public:
    void note_scene_draw_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1);

    explicit DKSurfaceCache(DKState &state);
    void cleanup();

    SurfaceRetrieveResult retrieve_color_surface_for_framebuffer(MemState &mem, SceGxmColorSurface *color);
    std::optional<TextureLookupResult> retrieve_color_surface_as_texture(const SceGxmTexture &texture, const SceGxmColorBaseFormat base_format, TextureViewport *texture_viewport, bool base_level_only, bool allow_raw_bits = false);
    std::optional<TextureLookupResult> retrieve_color_surface_as_cube_texture(const SceGxmTexture &texture, SceGxmColorBaseFormat base_format);
    DkBufExtents retrieve_color_surface_as_buffer(Address address, uint32_t size);

    SurfaceRetrieveResult retrieve_depth_stencil_for_framebuffer(SceGxmDepthStencilSurface *depth_stencil, const uint32_t width, const uint32_t height);
    bool begin_ds_scene_depth_check(const SceGxmDepthStencilSurface &depth_stencil, bool this_scene_stores, Address scene_color_addr);
    void resolve_ds_scene_end(bool scene_wrote_depth);
    bool try_transfer_depth_gpu(Address src_address, Address dst_address, uint32_t width, uint32_t height);
    const uint8_t *prepare_color_transfer(const SceGxmTransferImage &source, const SceGxmTransferImage &destination, SceGxmTransferColorKeyMode key_mode);

    std::optional<TextureLookupResult> retrieve_depth_stencil_as_texture(const SceGxmTexture &texture, TextureViewport *texture_viewport);

    void retrieve_scene_targets(MemState &mem, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
        SurfaceRetrieveResult &color_result, SurfaceRetrieveResult &ds_result, uint32_t &width, uint32_t &height);

    // A transfer reads from the address: what scene ends left on the GPU of the surface there is written back first
    void store_transfer_source(Address source_address, uint32_t source_size);
    // Called when a transfer writes to address without going through its surface, if it has one
    void note_cpu_write(Address address);
    std::map<Address, ColorSurfaceCacheInfo *>::iterator find_color_surface_containing(Address address, uint32_t size);

    // if non-null, the work of surface_sync_work must be queued once its commands are submitted
    ColorSurfaceCacheInfo *perform_surface_sync(BufferSyncRequest &copy, bool scene_end = false);
    std::optional<HostWork> surface_sync_work(ColorSurfaceCacheInfo &surface, const BufferSyncRequest &copy);

    // Called after the render has been done
    void perform_buffer_surface_sync(const MemState &mem, const BufferSyncRequest &request);
    void perform_post_surface_sync(const MemState &mem, const PostSurfaceSyncRequest &request);

    // Return the slot of the image to be displayed on the screen, BLANK_IMAGE_SLOT if there is none
    // Viewport should already have its fields width and height filled
    uint32_t sourcing_color_surface_for_presentation(Ptr<const void> address, uint32_t pitch, Viewport &viewport);

    void set_render_target(DKRenderTarget *new_target) {
        target = new_target;
    }

#ifdef VITA3K_IDENTITY_MEMORY
    void set_write_watch_enabled(bool enabled) {
        write_watch_enabled = enabled;
    }
#endif
};

} // namespace renderer::deko3d
