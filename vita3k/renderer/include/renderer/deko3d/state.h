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

#ifdef VITA3K_IDENTITY_MEMORY
#include <renderer/deko3d/guest_mirror.h>
#endif
#include <renderer/deko3d/overlay_renderer.h>
#include <renderer/deko3d/screen_renderer.h>
#include <renderer/deko3d/shader_cache.h>
#include <renderer/deko3d/surface_cache.h>
#include <renderer/deko3d/types.h>

#include <mutex>
#include <thread>

struct Config;

namespace renderer::deko3d {

constexpr int MAX_FRAMES_RENDERING = 3;

struct DKState : public renderer::State {
    MemState *mem = nullptr;

    std::vector<DKContext *> contexts;

    DkDevice device = nullptr;
    DkQueue queue = nullptr;
    // Two lists are recorded at a time: the draws, and what has to run before them (uploads, surface copies)
    DkCmdBuf cmd = nullptr;
    DkCmdBuf pre_cmd = nullptr;

    DKSurfaceCache surface_cache;
    ShaderCache shader_cache;
    DKTextureCache texture_cache;
    ScreenRenderer screen_renderer;
    OverlayRenderer overlay_renderer;

    Heap image_heap;
    std::array<Ring, RING_COUNT> rings;

    Block image_descriptors;
    Block sampler_descriptors;
    std::vector<uint32_t> free_image_slots;
    Image blank_image;

    // command memory is handed out in chunks
    std::vector<Block> command_blocks;
    std::vector<std::pair<uint32_t, uint32_t>> free_command_chunks;
    // chunk of pre_cmd, kept between submissions while nothing is recorded in it
    std::pair<uint32_t, uint32_t> pre_chunk{};
    bool has_pre_chunk = false;

    std::array<Submission, MAX_SUBMISSIONS> submissions;
    // the one being recorded, and the oldest one still pending
    uint64_t submission_head = 0;
    uint64_t submission_tail = 0;
    // what was recorded has something the CPU reads
    bool pending_cpu_read = false;

    // while a draw is prepared, its ring data outlives the submissions made to free room
    bool draw_data_held = false;
    std::array<uint64_t, RING_COUNT> held_ring_heads{};

    // Draws need a barrier to read what a transfer wrote. On the Switch 2, copies run on another engine than the
    // draws and the blits, and only a full barrier orders the two.
    enum struct Transfer : uint8_t {
        None,
        Upload,
        Copy
    };
    struct EngineOrder {
        Transfer transfer_pending = Transfer::None;
        // since the last full barrier (Switch 2)
        bool has_drawn = true;
        bool has_copied = false;
    };
    EngineOrder order;
    EngineOrder pre_order;

    // goes up when the queue no longer has the state that the draws of a context left
    uint64_t queue_state_generation = 1;

    // a program wrote to guest memory since the last barrier
    bool memory_stores_pending = false;
    // a storage buffer has other data than when the caches of the shaders were invalidated last
    bool storage_changed = true;

    uint64_t frame_timestamp = 1;
    // submission_head at the end of the last frames
    std::array<uint64_t, MAX_FRAMES_RENDERING> frame_submissions{};

    std::map<Address, MappedMemory, std::greater<Address>> mapped_memories;
    // the completion thread looks mappings up too
    std::mutex mapped_memories_mutex;
#ifdef VITA3K_IDENTITY_MEMORY
    // the mapping that the last vertices or indices were in
    Address last_mapping_begin = 0;
    uint64_t last_mapping_end = 0;
    GuestMirror guest_mirror;
    bool has_guest_mirror = false;
    // vertices are copied draw by draw without it
    bool use_guest_mirror = false;
#else
    // off with the other memory mapping settings
    bool import_guest_memory = true;
#endif

    // imported ranges already cleaned from the CPU caches since TextureCache::hash_generation last changed
    struct CleanedRange {
        uintptr_t begin;
        uintptr_t end;
        // clean_count after its last part was cleaned
        uint64_t clean;
    };
    std::array<CleanedRange, 16> cleaned_ranges{};
    uint32_t cleaned_range_count = 0;
    uint32_t cleaned_range_next = 0;
    uint64_t cleaned_generation = 0;
    uint64_t clean_count = 0;
    // clean_count when the caches of the shaders were invalidated last
    uint64_t invalidated_clean = 0;
#ifndef VITA3K_IDENTITY_MEMORY
    // and the last one that was flushed
    uintptr_t flushed_begin = 0;
    uintptr_t flushed_end = 0;
    uint64_t flushed_generation = 0;
#endif

    // the fences that the completion queue waits for, by their number
    std::deque<std::pair<uint64_t, DkFence>> queued_fences;
    std::mutex queued_fences_mutex;
    uint64_t last_fence_number = 0;
    // how far the completion thread has read the readback ring
    std::atomic<uint64_t> readback_processed_head{ 0 };
    // and how far it was asked to
    uint64_t readback_requested_head = 0;

    bool surface_sync_clamp_rt = true;

    // Zcull cannot follow a depth written by the shader (Switch 1): it is off for those draws, and invalidated after them
    bool zcull_off = false;
    bool zcull_stale = false;

    DKState();

    bool init() override;
    bool create(const Config &config);
    void late_init(const Config &cfg, const std::string_view game_id, MemState &mem) override;
    void set_app(const char *title_id, const char *self_name) override;
    void cleanup() override;
    void end_scene(renderer::Context &scene_context, MemState &mem, const ColorSurfaceDesc &surface, bool store, bool watch_reads) override;
    bool wait_fence(uint64_t fence, bool wait) override;
    void store_transfer_source(MemState &mem, Address address, uint32_t size) override {
        surface_cache.store_transfer_source(address, size);
    }
    void note_transfer_write(Address address) override {
        surface_cache.note_cpu_write(address);
    }

    TextureCache *get_texture_cache() override {
        return &texture_cache;
    }

    void render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) override;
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
    // 0 when the range is not in an imported mapping
    DkGpuAddr get_matching_mapping(Address address, uint32_t size);
    // at most up to the end of the mapping, size 0 if it is not imported
    DkBufExtents get_mapping_from(Address address, uint32_t size);
    // before the GPU reads imported memory, returns the clean that brought the range up to date
    uint64_t clean_guest_range(void *host, uint32_t size);
#ifndef VITA3K_IDENTITY_MEMORY
    // before the GPU writes to it: a later write-back of the CPU caches must not undo that
    void flush_guest_range(void *host, uint32_t size);
#endif

    std::string_view get_gpu_name() override;

    void precompile_shader(const ShadersHash &hash, const Config &cfg) override;
    bool prepare_shader(const SceGxmProgram &program) override;
    bool is_prepared(const std::string &signature) override;
    void set_prepared(const std::string &signature) override;
    void preclose_action() override;
    void wait_gpu_idle() override;

    bool create_image(Image &image, DkImageFormat format, uint32_t width, uint32_t height, uint32_t flags,
        uint32_t mip_levels = 1, bool is_cube = false, uint32_t array_layers = 0);
    // once the work recorded so far is done
    void destroy_image(Image &image);
    // BLANK_IMAGE_SLOT when the table is full
    uint32_t allocate_image_slot(const DkImageView &view);
    void free_image_slot(uint32_t slot);
    void write_sampler(uint32_t slot, const DkSampler &sampler);

    // false after a GPU error: the library aborts if the queue is used again
    bool queue_usable();
    void begin_commands();
    // runs once the GPU is done with what was recorded so far
    void defer(std::function<void()> &&cleanup);
    DkFence submit();
    // Releases what finished submissions held. With wait, the oldest one is waited for first, false if none was pending.
    bool collect_submissions(bool wait, bool even_if_aborted = false);
    // also while the session stops, before resources are freed
    void wait_idle();
    // the work queued after it waits for the fence
    void push_fence_wait(const DkFence &fence);
    // what was read back so far is free once the completion thread gets there
    HostWork readback_done_work();
    void release_readback();
    void new_frame();

    Submission &current_submission() {
        return submissions[submission_head % MAX_SUBMISSIONS];
    }

    // before the first ring allocation of a draw
    void hold_draw_data() {
        if (draw_data_held)
            return;
        draw_data_held = true;
        for (size_t i = 0; i < rings.size(); i++)
            held_ring_heads[i] = rings[i].get_head();
    }
    void release_draw_data() {
        draw_data_held = false;
    }

    // before a copy
    void copy_barrier(bool upload = false) {
        copy_barrier(cmd, order, upload);
    }
    void blit_barrier() {
        blit_barrier(cmd, order);
    }
    // before a draw or a clear
    void draw_barrier() {
        draw_barrier(cmd, order);
    }
    // the same for pre_cmd
    void pre_copy_barrier(bool upload = false) {
        copy_barrier(pre_cmd, pre_order, upload);
    }
    void pre_blit_barrier() {
        blit_barrier(pre_cmd, pre_order);
    }
    void pre_draw_barrier() {
        draw_barrier(pre_cmd, pre_order);
    }

    // Fullscreen pass writing raw 32-bit words before the scene draws.
    void bind_word_copy(const Image &destination, uint32_t mip, const DkShader &fragment);

    // gives both lists to the queue without submitting them, and starts new ones
    void queue_commands();
    void bind_descriptor_tables();

private:
#ifdef __SWITCH2__
    static void full_barrier(DkCmdBuf list, EngineOrder &order) {
        dkCmdBufBarrier(list, DkBarrier_Full, DkInvalidateFlags_Image);
        order.has_drawn = false;
        order.has_copied = false;
    }
#endif
    static void copy_barrier(DkCmdBuf list, EngineOrder &order, bool upload) {
#ifdef __SWITCH2__
        if (order.has_drawn)
            full_barrier(list, order);
        order.has_copied = true;
#endif
        if (!upload)
            order.transfer_pending = Transfer::Copy;
        else if (order.transfer_pending == Transfer::None)
            order.transfer_pending = Transfer::Upload;
    }
    static void blit_barrier(DkCmdBuf list, EngineOrder &order) {
#ifdef __SWITCH2__
        if (order.has_drawn || order.has_copied)
            full_barrier(list, order);
        order.has_drawn = true;
#endif
        order.transfer_pending = Transfer::Copy;
    }
    static void draw_barrier(DkCmdBuf list, EngineOrder &order) {
        if (order.transfer_pending != Transfer::None) {
#ifdef __SWITCH2__
            full_barrier(list, order);
#else
            dkCmdBufBarrier(list, order.transfer_pending == Transfer::Copy ? DkBarrier_Fragments : DkBarrier_None, DkInvalidateFlags_Image);
#endif
            order.transfer_pending = Transfer::None;
        }
        order.has_drawn = true;
    }

    bool add_command_memory(DkCmdBuf list, size_t min_size);
    static void add_command_memory_callback(void *user_data, DkCmdBuf list, size_t min_size);
    // gives both lists to the queue, the draws last
    void finish_lists();
    void discard_lists();
};

} // namespace renderer::deko3d
