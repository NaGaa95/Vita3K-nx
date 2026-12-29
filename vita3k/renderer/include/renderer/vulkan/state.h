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

#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/vulkan/overlay_renderer.h>
#include <renderer/vulkan/pipeline_cache.h>
#include <renderer/vulkan/screen_renderer.h>
#include <renderer/vulkan/surface_cache.h>
#include <renderer/vulkan/types.h>

#include <chrono>
#include <mutex>

struct Config;
struct DisplayFrameInfo;

namespace renderer::vulkan {

inline constexpr bool enable_depth_clamp = true;

enum class LinuxSurfaceType {
    Unknown,
    Wayland,
    Xlib,
    Xcb
};

struct Viewport {
    uint32_t offset_x;
    uint32_t offset_y;
    uint32_t width;
    uint32_t height;
    uint32_t texture_width;
    uint32_t texture_height;
};

struct VKState : public renderer::State {
    bool support_native_unaligned_vertex_input = false;
#ifdef __SWITCH__
    // A refused host import turns the method off for the session.
    bool switch_external_mapping_broken = false;
#endif

    // Buffer accesses need CPU-side work: Double Buffer re-uploads them,
    // Switch External Host maintains the CPU cache.
    bool need_cpu_buffer_sync() const {
        return mapping_method == MappingMethod::DoubleBuffer
#ifdef __SWITCH__
            || mapping_method == MappingMethod::ExernalHost
#endif
            ;
    }

    struct OneTimeCommand {
        vk::CommandBuffer buffer;
        std::unique_lock<std::mutex> command_pool_lock;
    };

    MemState *mem;

    // every live context, they all use the fences of the frames
    std::vector<VKContext *> contexts;
    std::vector<vk::QueryPool> free_visibility_pools;

    // 0 = automatic, > 0 = order in instance.enumeratePhysicalDevices
    int gpu_idx;

    VKSurfaceCache surface_cache;
    PipelineCache pipeline_cache;
    VKTextureCache texture_cache;

    vk::Instance instance;
    vk::Device device;

    ScreenRenderer screen_renderer;
    OverlayRenderer overlay_renderer;

    // Used for memory allocation and general query later.
    vk::PhysicalDevice physical_device;
    vk::PhysicalDeviceProperties physical_device_properties;
    vk::PhysicalDeviceFeatures physical_device_features;
    vk::PhysicalDeviceMemoryProperties physical_device_memory;
    std::vector<vk::QueueFamilyProperties> physical_device_queue_families;
    vk::Format deep_stencil_use;
    // Whether images of this format can be scaled with a blit
    bool can_scale_depth = false;

    vma::Allocator allocator;

    uint32_t general_family_index = 0;
    uint32_t transfer_family_index = 0;
    uint32_t general_queue_last = 0;
    uint32_t transfer_queue_last = 0;
    vk::Queue general_queue;
    vk::Queue transfer_queue;

    // Vulkan queues and command pools require external synchronization.  The
    // renderer can submit work from the render, texture, and surface-sync
    // threads, so all access to the shared general queue is serialized here.
    std::mutex general_queue_mutex;

    // These might be merged into one queue, but for now they are different.
    vk::CommandPool general_command_pool;
    // One-time uploads/transitions have a dedicated pool. Keeping them out of
    // the general pool also prevents their worker-thread recording from racing
    // with swapchain command-buffer recording.
    vk::CommandPool one_time_command_pool;
    std::mutex one_time_command_pool_mutex;
    // Transfer pool has transient bit set.
    vk::CommandPool transfer_command_pool;
    // command pool which can be used from multiple thread
    vk::CommandPool multithread_command_pool;
    std::mutex multithread_pool_mutex;

    // objects for which one copy is needed for every frame being rendered at the same time
    std::array<FrameObject, MAX_FRAMES_RENDERING> frames;
    // shared by all the contexts, like the frame objects
    uint64_t frame_timestamp = 1;
    // frame_timestamp % MAX_FRAMES_RENDERING
    int current_frame_idx = 1;

    // vector of descriptor pools used for the frame descriptor, they are not really used anywhere
    // but it's better to keep a reference to them somewhere
    std::deque<vk::DescriptorPool> frame_descriptor_pools;

    // only used when memory mapping is enabled
    std::map<Address, MappedMemory, std::greater<Address>> mapped_memories;
    // the wait thread looks mappings up while the render thread adds and removes them
    std::mutex mapped_memories_mutex;
    // used with double buffer memory trapping
    BufferTrapping buffer_trapping;
    // modify the behavior of trapping on vertex buffers if there are shader stores
    bool has_shader_store = false;

    vkutil::Image default_image;
    vkutil::Image default_raw_image;
    // bound in place of the mask of the render targets which have none
    vkutil::Image default_mask;
    vkutil::Buffer default_buffer;

    bool support_fsr = false;
    bool support_float16 = false;
    bool support_unclamped_depth = false;
    bool support_pipeline_creation_cache_control = false;
    // Pipeline creation tells whether its pipeline cache had the pipeline (counted as compiled only when not).
    bool support_pipeline_creation_feedback = false;
    // support for the VK_KHR_uniform_buffer_standard_layout extension, needed for memory mapping and texture viewport
    bool support_standard_layout = false;
    bool support_rasterized_order_access = false;
    bool surface_sync_clamp_rt = true;
    bool support_native_rgba4_surface = false;
    LinuxSurfaceType linux_surface_type = LinuxSurfaceType::Unknown;

#ifdef __ANDROID__
    bool support_android_buffer_import = false;
    bool support_unix_fd_import = false;
#endif

    VKState(int gpu_idx);

    void submit_general(const vk::SubmitInfo &submit_info, vk::Fence fence = {},
        const char *stage = "general queue submission");
    void submit_general_sequence(const std::vector<vk::CommandBuffer> &commands, vk::Fence fence = {});
    void wait_upload_fence(vk::Fence fence);
    vk::Result present_general(const vk::PresentInfoKHR &present_info);
    // extra_present: another swapchain's image the submission renders too (GameShare's guest screen)
    vk::Result submit_and_present_general(const vk::SubmitInfo &submit_info,
        vk::Fence fence, const vk::PresentInfoKHR &present_info, const vk::PresentInfoKHR *extra_present = nullptr);
    void wait_device_idle();
    OneTimeCommand create_one_time_command();
    void submit_one_time_command(OneTimeCommand command,
        const char *stage = "one-time command submission");

    bool init() override;
    bool create(std::unique_ptr<renderer::State> &state, const Config &config);
    void late_init(const Config &cfg, const std::string_view game_id, MemState &mem) override;
    void cleanup() override;
    void end_scene(renderer::Context &scene_context, MemState &mem, const SurfaceDesc &surface, bool store, bool watch_reads) override;
    bool wait_fence(uint64_t fence, bool wait) override;
    void store_transfer_source(MemState &mem, Address address, uint32_t size) override {
        surface_cache.store_transfer_source(address, size);
    }
    void note_transfer_write(Address address) override {
        surface_cache.note_cpu_write(address);
    }
    // Queue what brings a finished copy of the GPU to guest memory
    void push_buffer_sync(const BufferSyncRequest &request);
    HostWork post_surface_sync_work(ColorSurfaceCacheInfo &surface);
    void run_buffer_sync(const BufferSyncRequest &request);

    TextureCache *get_texture_cache() override {
        return &texture_cache;
    }

    void render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) override;
    // Diagnostic: where the shown frames come from (the game's GPU surface or its
    // memory), logged when that changes, and 600 frames in, how much of the
    // shown frame is not black.
    void log_presentation(const DisplayFrameInfo &frame, bool from_surface, MemState &mem);
    uint64_t presented_frames = 0;
    std::string presentation_last;
    int presentation_logs = 0;
    void swap_window() override;
    std::vector<uint32_t> dump_frame(DisplayState &display, uint32_t &width, uint32_t &height) override;

    uint32_t get_features_mask() override;
    int get_supported_filters() override;
    void set_screen_filter(const std::string_view &filter) override;
    int get_max_anisotropic_filtering() override;
    void set_anisotropic_filtering(int anisotropic_filtering) override;
    int get_max_2d_texture_width() override;
    void set_async_compilation(bool enable) override;

    bool map_memory(MemState &mem, Ptr<void> address, uint32_t size) override;
    void unmap_memory(MemState &mem, Ptr<void> address) override;
    // return the matching buffer and offset for the memory location
    std::tuple<vk::Buffer, uint32_t> get_matching_mapping(const Ptr<void> address);
    // return the GPU buffer device address and valid relative byte range
    std::tuple<vk::DeviceAddress, int32_t, int32_t> get_matching_device_address(const Address address);
    std::string_view get_gpu_name() override;
    uint32_t get_gpu_version() override;

    void precompile_shader(const ShadersHash &hash, const Config &cfg) override;
    bool prepare_shader(const SceGxmProgram &program) override {
        return pipeline_cache.prepare_shader(program);
    }
    std::vector<Sha256Hash> prepared_shaders_copy() override {
        return pipeline_cache.prepared_shaders_copy();
    }
    void preclose_action() override;
    void wait_gpu_idle() override;

    inline FrameObject &frame() {
        return frames[current_frame_idx];
    }
};
} // namespace renderer::vulkan
