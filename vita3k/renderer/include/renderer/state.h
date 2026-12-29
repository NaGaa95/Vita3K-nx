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

#include <features/state.h>
#include <renderer/commands.h>
#include <renderer/completion.h>
#include <renderer/frame_host.h>
#include <renderer/surface_tracking.h>
#include <renderer/types.h>
#include <threads/queue.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

struct DialogState;
struct DisplayState;
struct GxmState;
struct Config;

namespace overlay {
class display_manager;
}

namespace app {
class AppSessionController;
}

enum struct MappingMethod : int {
    Disabled,
    DoubleBuffer,
    ExernalHost,
    PageTable,
    NativeBuffer // Only available in android
};

namespace renderer {

// Shader preparation's search (State::prepare_search): the programs it finds, handed
// to the translators while it is still reading the game's files.
struct ShaderPrepareFeed {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::vector<uint32_t>> programs; // found so far, word-aligned GXP programs
    size_t taken = 0; // how many of them the translators took
    bool finished = false;
    std::atomic<uint64_t> bytes_done{ 0 }, bytes_total{ 0 };
    std::atomic<bool> stop{ false };

    // The search waits while this many programs wait for a translator: it reads far
    // faster than they translate, and a game with tens of thousands of programs had
    // them all in memory at once (Resident Evil Revelations 2 ran out of memory while
    // preparing, 2026-12).
    static constexpr size_t MAX_WAITING = 256;

    void add(std::vector<uint32_t> &&program) {
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return programs.size() - taken < MAX_WAITING || stop.load(); });
            if (stop.load())
                return;
            programs.push_back(std::move(program));
        }
        changed.notify_all();
    }
    void finish() {
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        changed.notify_all();
    }
};

struct PerformanceOverlayState {
    bool enabled = false;
    int position = 0;
    int detail = 0;

    // Set once the first measurement is in; fps itself rounds to 0 during heavy loads.
    bool has_data = false;
    uint32_t fps = 0;
    uint32_t avg_fps = 0;
    uint32_t min_fps = 0;
    uint32_t max_fps = 0;
    uint32_t ms_per_frame = 0;
    // The frames shown a second with frame generation's ("FPS: 30 → 60"), 0 while it adds none
    uint32_t shown_fps = 0;
    std::array<float, 20> fps_values = {};
    uint32_t fps_values_count = 0;
    uint32_t current_fps_offset = 0;
};

class TextureCache;

enum struct Filter : int {
    NEAREST = 1 << 0,
    BILINEAR = 1 << 1,
    BICUBIC = 1 << 2,
    FXAA = 1 << 3,
    SMAA = 1 << 4,
    FSR = 1 << 5,
};

struct State {
    fs::path cache_path;
    fs::path log_path;
    fs::path shared_path;
    fs::path static_assets;
    fs::path vita_fs_path;
    fs::path shaders_path;
    fs::path shaders_log_path;

    FrameHost *frame = nullptr;

    Backend current_backend;
    FeatureState features;
    float res_multiplier;
    bool disable_surface_sync;
    // Where guest reads of render targets cannot be trapped (the Switch), with
    // surface sync on: 0 writes every linear render target back at the end of
    // each scene. N > 0 writes back only what that scene's draws of at most N
    // pixels (viewport and scissor, native resolution) covered; a target is
    // written back whole again once a GXM transfer or a GPU buffer read uses
    // its memory. Read by the render thread at each scene end.
    std::atomic<uint32_t> surface_sync_max_pixels{ 0 };
    bool stretch_the_display_area;
    bool fullscreen_hd_res_pixel_perfect;
    bool fullscreen = false;

    // The rectangle a frame of the given aspect fills in a drawable of width by height
    DisplayRect display_rect(float aspect, uint32_t width, uint32_t height) const;

    Context *context;

    GXPPtrMap gxp_ptr_map;
    Queue<CommandList> command_buffer_queue;
#ifdef VITA3K_SWITCH32
    // The least room there is in the queue, and the lists of the frame so far (submit_command_list)
    uint32_t min_pending_lists = 0;
    std::atomic<uint32_t> frame_command_lists{ 0 };
#endif
    std::condition_variable command_finish_one;
    std::mutex command_finish_one_mutex;

    std::condition_variable notification_ready;
    std::mutex notification_mutex;

    // How many frames the game ended, of how many the render thread ran the commands and of how many the GPU is done
    std::atomic<uint64_t> submitted_display_frames{ 0 };
    std::atomic<uint64_t> consumed_display_frames{ 0 };
    std::atomic<uint64_t> completed_display_frames{ 0 };
    std::condition_variable display_frame_done;
    std::mutex display_frame_mutex;

    void mark_consumed_display_frame(uint64_t frame_id) {
        {
            const std::lock_guard<std::mutex> lock(display_frame_mutex);
            if (frame_id > consumed_display_frames.load(std::memory_order_relaxed))
                consumed_display_frames.store(frame_id, std::memory_order_release);
        }
        display_frame_done.notify_all();
    }

    void wait_for_consumed_display_frame(uint64_t target_frame) {
        if (consumed_display_frames.load(std::memory_order_acquire) >= target_frame)
            return;
        std::unique_lock<std::mutex> lock(display_frame_mutex);
        while (consumed_display_frames.load(std::memory_order_acquire) < target_frame
            && !render_abort.load(std::memory_order_relaxed)
            && !device_lost.load(std::memory_order_acquire)
            && !command_buffer_queue.is_aborted()) {
            display_frame_done.wait_for(lock, std::chrono::milliseconds(5));
        }
    }

    void mark_display_frame_done(uint64_t frame_id) {
        {
            const std::lock_guard<std::mutex> lock(display_frame_mutex);
            if (frame_id > completed_display_frames.load(std::memory_order_relaxed))
                completed_display_frames.store(frame_id, std::memory_order_release);
        }
        display_frame_done.notify_all();
    }

    void wait_for_display_frame(uint64_t target_frame) {
        if (completed_display_frames.load(std::memory_order_acquire) >= target_frame)
            return;
        std::unique_lock<std::mutex> lock(display_frame_mutex);
        while (completed_display_frames.load(std::memory_order_acquire) < target_frame
            && !render_abort.load(std::memory_order_relaxed)
            && !device_lost.load(std::memory_order_acquire)
            && !command_buffer_queue.is_aborted()) {
            display_frame_done.wait_for(lock, std::chrono::milliseconds(5));
        }
    }

    // What the guest sees once the GPU is done
    CompletionQueue completions;
    ReadbackBufferPool readback_buffers;
    CpuReadWatch cpu_read_watch;
    SurfaceWrites surface_writes;
    // Whether the CPU accesses to the surfaces can be seen, by protecting their memory
    bool can_protect_memory = true;
    // Whether the backend uses surface_writes and cpu_read_watch. Vulkan and Deko3D compare the memory of their surfaces
    // instead, as the Switch can't resume a page fault.
    bool tracks_surfaces = true;
    // What the scene that ends writes to guest memory without the guest waiting for it, queued after its notifications
    std::vector<CompletionWork> late_work;

    std::vector<ShadersHash> shaders_cache_hashs;
    std::string shader_version;

    int last_scene_id = 0;

    // on Vulkan, this is actually the number of pipelines compiled
    std::atomic<uint32_t> shaders_count_compiled{ 0 };
    uint32_t programs_count_pre_compiled = 0;

    bool should_display;

    std::atomic<bool> async_flip_requested{ false };
    std::atomic<int> pending_vsync{ -1 };
    std::atomic<float> fsr_sharpness{ 0.8f };
    std::atomic<bool> mako_scaler_enabled{ false };
    std::atomic<uint32_t> mako_scaler_sharpness{ 50 };
    std::atomic<bool> mako_smaa_enabled{ false };

    std::unique_ptr<std::thread> render_thread;
    // Set by the render loop itself, so that other threads can tell whether they are on it without
    // reading render_thread, which is assigned after the loop starts
    std::atomic<std::thread::id> render_thread_id{};
    std::atomic<bool> render_abort{ false };
    // Set when the Vulkan device is lost (GPU fault). No further frame can
    // be produced; the frontend closes the session cleanly instead of letting
    // the failed submit unwind into std::terminate.
    std::atomic<bool> device_lost{ false };
    // work that needs the render thread's GL context, requested from other threads
    std::mutex render_tasks_mutex;
    std::vector<std::function<void()>> render_tasks;
    // lets the batch loop hand over to the render loop, which runs the tasks
    std::atomic<bool> render_tasks_pending{ false };

    // Precompiling first loads the shaders (from the cache or translated again), then compiles them
    enum class PrecompileStage {
        Loading,
        Compiling,
    };
    using PrecompileProgress = std::function<void(PrecompileStage stage, int done, int total)>;
    // The player chose to leave the precompilation (batch.cpp)
    std::atomic<bool> precompile_stop{ false };
    bool precompile_aborted() const {
        return render_abort.load(std::memory_order_relaxed) || precompile_stop.load(std::memory_order_relaxed);
    }

    std::vector<ShadersHash> precompile_queue;
    bool precompile_requested = false;
    int precompile_progress = 0;
    int precompile_total = 0;
    std::string precompile_bg_path;

    // Shader preparation: GXP programs found in the game's files before its first
    // run (app/src/shader_prepare.cpp), translated during the boot step above so
    // the game finds them on disk instead of translating them in play. The search
    // runs on its own thread in that step and feeds the translators as it goes.
    // Prepared shaders are listed in prepared-vk.dat and loaded at their first use;
    // the manifest (shaders_cache_hashs) still lists only the ones a game has used.
    std::function<void(ShaderPrepareFeed &)> prepare_search;
    std::string prepare_signature;
    // Preparation stopped before the end (B, or the game closed): the list stays on file
    // as cut short when the game writes it again, so its next start goes on.
    bool prepare_cut_short = false;
    // B held on the preparation screen: the session goes back to the home screen.
    std::atomic<bool> precompile_back_requested{ false };
    // The game's files behind prepare_signature ("<path>\t<size>" lines), kept beside the
    // prepared list so a later start can say which files changed.
    std::string prepare_files;
    std::set<Sha256Hash> prepared_shaders;
    // Set when a draw dropped a prepared shader (its own hints differ); the list is
    // written again with the pipeline cache.
    std::atomic<bool> prepared_shaders_changed{ false };

    // The first mask updates and scene masks go to the log (vulkan/scene.cpp, context.cpp).
    std::atomic<int> mask_logs{ 0 };

    // only support disabled by default
    int supported_mapping_methods_mask = 1;
    MappingMethod mapping_method = MappingMethod::Disabled;

    // used for driver bug workaround
    bool is_adreno_stock = false;
    bool is_adreno_turnip = false;

    // Non-owning pointer to the overlay display manager
    overlay::display_manager *overlay_manager = nullptr;
    bool show_compile_shaders = true;
    bool shader_debug_dump = false;

    // front touchscreen pointer driven by the gamepad right stick, written by the touch module
    // (positions are normalized 0..1 on the touchscreen) and drawn as an overlay
    std::atomic<bool> stick_cursor_visible{ false };
    std::atomic<bool> stick_cursor_pressed{ false };
    std::atomic<bool> stick_cursor_rear{ false };
    std::atomic<float> stick_cursor_x{ 0.5f };
    std::atomic<float> stick_cursor_y{ 0.5f };

    uint32_t m_shaders_compiled_count = 0;
    std::chrono::steady_clock::time_point m_shaders_compiled_time{};

    std::atomic<bool> paused{ false };
    std::optional<std::reference_wrapper<app::AppSessionController>> app_session_controller;

    // Non-owning pointer to dialog state for native common dialog overlays.
    DialogState *common_dialog = nullptr;
    int sys_date_format = 0;
    int sys_lang = 0;
    int sys_button = 0;

    PerformanceOverlayState perf_overlay;
    // The frames frame generation (LSFG) has shown, for the performance overlay
    std::atomic<uint64_t> generated_frames{ 0 };
    // Delta of generated frames presented since the last SaltyNX report (Switch 1)
    mutable std::atomic<uint32_t> saltynx_generated_frames{ 0 };
    // Set by the render loop before render_frame/swap_window so Vulkan LSFG distinguishes new game frames
    bool last_present_is_new_frame = false;

    void update_overlays();
    void init_overlay_font_dirs();

    virtual bool init() = 0;
    virtual void cleanup() {};
    virtual void late_init(const Config &cfg, const std::string_view game_id, MemState &mem) = 0;

    virtual TextureCache *get_texture_cache() = 0;

    virtual void render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) = 0;
    virtual void swap_window() = 0;
    virtual bool set_current() { return true; }
    virtual void done_current() {}
    // perform a screenshot of the (upscaled) frame to be rendered and return it in a vector in its rgba8 format
    virtual std::vector<uint32_t> dump_frame(DisplayState &display, uint32_t &width, uint32_t &height) = 0;
    // return a mask of the features which can influence the compiled shaders
    virtual uint32_t get_features_mask() {
        return 0;
    }
    // return a bitmask with the Filter enum values of the supported enum filters
    virtual int get_supported_filters() = 0;
    virtual void set_screen_filter(const std::string_view &filter) = 0;
    void set_fsr_sharpness(float sharpness);
    void set_mako_scaler(bool enable) {
        mako_scaler_enabled.store(enable, std::memory_order_relaxed);
    }
    void set_mako_sharpness(int sharpness) {
        mako_scaler_sharpness.store(static_cast<uint32_t>(std::clamp(sharpness, 0, 100)), std::memory_order_relaxed);
    }
    void set_mako_smaa(bool enable) {
        mako_smaa_enabled.store(enable, std::memory_order_relaxed);
    }
    void record_saltynx_generated(uint32_t count) {
        if (count > 0)
            saltynx_generated_frames.fetch_add(count, std::memory_order_relaxed);
    }
    uint32_t take_saltynx_generated() const {
        return saltynx_generated_frames.exchange(0, std::memory_order_relaxed);
    }
    virtual int get_max_anisotropic_filtering() = 0;
    virtual void set_anisotropic_filtering(int anisotropic_filtering) = 0;
    virtual int get_max_2d_texture_width() = 0;
    virtual void set_async_compilation(bool enable) {}
    virtual void set_surface_sync_state(bool disable) {
        disable_surface_sync = disable;
    }
    void set_surface_sync_max_pixels(int pixels) {
        surface_sync_max_pixels.store(pixels > 0 ? static_cast<uint32_t>(pixels) : 0, std::memory_order_relaxed);
    }
    void set_vsync_state(bool enable) {
        pending_vsync.store(enable ? 1 : 0, std::memory_order_relaxed);
    }
    void set_stretch_display(bool enable) {
        stretch_the_display_area = enable;
    }
    void stretch_hd_pixel_perfect(bool enable) {
        fullscreen_hd_res_pixel_perfect = enable;
    }
    void set_fullscreen(bool enable) {
        fullscreen = enable;
    }
    virtual bool map_memory(MemState &mem, Ptr<void> address, uint32_t size) {
        return true;
    }
    virtual void unmap_memory(MemState &mem, Ptr<void> address) {}
#ifdef __ANDROID__
    void set_turbo_mode(bool set);
#endif

    // Ends the scene of context on the GPU and queues what the guest sees of it, but for its notifications: the results
    // of its visibility tests, and the pixels of surface if store is true. With watch_reads, the CPU reads of the surface
    // are watched once its pages hold them.
    virtual void end_scene(Context &context, MemState &mem, const SurfaceDesc &surface, bool store, bool watch_reads) = 0;
    // Whether depth and stencil samples can be stored to guest memory and loaded from it. Only for the backends with
    // tracks_surfaces, like the two after it.
    virtual bool can_store_samples(bool depth) const { return false; }
    // Copies depth and stencil samples from guest memory to the image of surface, before the first draw of the scene. The ones
    // that loaded doesn't have become the background values.
    virtual void load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface) {}
    // Queues the store of the last pixels or samples drawn to surface, outside of its scene
    virtual void store_surface(const SurfaceDesc &surface) {}
    // Whether the GPU is done with the fence, which is then not used again. Waits a while for it if wait is true.
    virtual bool wait_fence(uint64_t fence, bool wait) = 0;
    // For the backends without tracks_surfaces: a transfer is about to read from address, so what scenes left on the GPU of
    // the surface there is written back first
    virtual void store_transfer_source(MemState &mem, Address address, uint32_t size) {}
    // A transfer writes from address on
    virtual void note_transfer_write(Address address) {}

    virtual uint32_t get_gpu_version() {
        return 0;
    }

    virtual std::string_view get_gpu_name() = 0;

    virtual void precompile_shader(const ShadersHash &hash, const Config &cfg) = 0;
    virtual void precompile_shaders(const std::vector<ShadersHash> &hashes, const Config &cfg, const PrecompileProgress &on_progress) {
        const int total = static_cast<int>(hashes.size());
        int done = 0;
        for (const ShadersHash &hash : hashes) {
            if (precompile_aborted())
                break;
            precompile_shader(hash, cfg);
            if (on_progress)
                on_progress(PrecompileStage::Compiling, ++done, total);
        }
    }
    // Translate one program ahead of its use (see prepare_search); false when
    // its translation depends on the draw, so it is left to the game's run.
    virtual bool prepare_shader(const SceGxmProgram &program) {
        return false;
    }
    // prepared_shaders as they are now, while preparation adds to them.
    virtual std::vector<Sha256Hash> prepared_shaders_copy() {
        return { prepared_shaders.begin(), prepared_shaders.end() };
    }
    // Whether preparation finished for the game files behind a signature, where it is
    // kept with the compiled shaders (Deko3D) and not in prepared-vk.dat.
    virtual bool is_prepared(const std::string &signature) {
        return false;
    }
    virtual void set_prepared(const std::string &signature) {}
    virtual void preclose_action() = 0;
    virtual void wait_gpu_idle() {}

    virtual ~State() = default;

    fs::path texture_folder() const {
        return shared_path / "textures";
    }

    void init_paths(const Root &root_paths) {
        cache_path = root_paths.get_cache_path();
        log_path = root_paths.get_log_path();
        shared_path = root_paths.get_shared_path();
        static_assets = root_paths.get_static_assets_path();
        vita_fs_path = root_paths.get_vita_fs_path();
    }

    virtual void set_app(const char *title_id, const char *self_name) {
#ifdef __SWITCH2__
        // The Switch 2's translated shaders and Vulkan pipeline cache are its
        // own (another GPU and Mesa build), so one SD card can serve both consoles.
        shaders_path = cache_path / "shaders-nx2" / title_id / self_name;
#else
        shaders_path = cache_path / "shaders" / title_id / self_name;
#endif
        shaders_log_path = log_path / "shaderlog" / title_id / self_name;
    }
};
} // namespace renderer
