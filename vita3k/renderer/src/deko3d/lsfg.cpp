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

#include <renderer/deko3d/lsfg.h>

#include <renderer/deko3d/state.h>
#include <renderer/lsfg_file.h>

#include <util/align.h>
#include <util/log.h>
#include <util/private_heap.h>
#include <util/switch_thread.h>

#include <switch.h>
#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif

#include <cstdio>

namespace renderer::deko3d {

namespace lsfg {

#ifdef __SWITCH2__
constexpr const char *CACHE_PATH = VITA3K_SWITCH_SD_DIR "cache/lsfg-drako3d";
#else
constexpr const char *CACHE_PATH = VITA3K_SWITCH_SD_DIR "cache/lsfg-deko3d";
#endif

static std::atomic<bool> session_prepared{ false };
static std::atomic<bool> session_enabled{ false };
// the setup failed, until it is requested again
static std::atomic<bool> session_failed{ false };
static Deko3DLSFG::Config session_config;
[[maybe_unused]] static bool session_output_120hz = false;

void begin_session(bool prepare, bool start_on, float flow_scale, bool performance_mode, bool output_120hz) {
    end_session();
    session_config.performance = performance_mode;
    session_config.flowDenominator = flow_scale >= 1.0f ? 1 : flow_scale == 0.5f ? 2
                                                                                 : 4;
    session_output_120hz = output_120hz;
    if (!prepare)
        return;

    if (!lsfg_file::is_installed()) {
        LOG_WARN("LSFG: {} is missing", lsfg_file::SHARED_PATH);
        return;
    }
    session_prepared = true;
    // Off unless the quick menu's button turned it on for this game
    session_enabled = start_on;
}

void end_session() {
    session_prepared = false;
    session_enabled = false;
    session_failed = false;
}

bool is_session_prepared() {
    return session_prepared.load(std::memory_order_acquire);
}

bool is_available() {
    return is_session_prepared();
}

bool is_enabled() {
    return is_session_prepared() && session_enabled.load(std::memory_order_acquire);
}

bool request_enabled(bool enabled) {
    if (!is_session_prepared())
        return false;
    session_failed = false;
    session_enabled = enabled;
    return true;
}

} // namespace lsfg

// the compiler needs a deep stack
constexpr size_t PREPARATION_STACK_SIZE = 4 * 1024 * 1024;

uint64_t FrameGeneration::now_ns() {
    return armTicksToNs(armGetSystemTick());
}

void *FrameGeneration::prepare(void *self) {
    FrameGeneration &generation = *static_cast<FrameGeneration *>(self);
    switch_pin_to_app_cores("LSFG shader thread");
    svcSetThreadPriority(CUR_THREAD_HANDLE, 63);
    const private_heap::ThreadHeap heap;
    generation.prepared = Deko3DLSFG::PrepareShaders(lsfg::session_config.performance, generation.cancel_preparation, lsfg_file::path(), lsfg::CACHE_PATH);
    generation.preparation_done.store(true, std::memory_order_release);
    return nullptr;
}

void FrameGeneration::update_shaders() {
    if (is_preparing && preparation_done.load(std::memory_order_acquire)) {
        pthread_join(preparation_thread, nullptr);
        is_preparing = false;
        if (prepared.error.empty() && !prepared.cancelled) {
            shader_directory = prepared.directory;
            LOG_INFO("LSFG: shaders ready in {}", shader_directory);
        } else if (!prepared.cancelled) {
            LOG_ERROR("LSFG: {}", prepared.error);
            failed = true;
        }
        prepared = {};
    }
    if (is_preparing || failed || !shader_directory.empty())
        return;

    LOG_INFO("LSFG: preparing the shaders of Lossless.dll, frames are generated once they are compiled");
    cancel_preparation = false;
    preparation_done = false;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, PREPARATION_STACK_SIZE);
    const int error = pthread_create(&preparation_thread, &attributes, prepare, this);
    pthread_attr_destroy(&attributes);
    is_preparing = error == 0;
    if (error) {
        LOG_ERROR("LSFG: could not start the thread that prepares the shaders ({})", error);
        failed = true;
    }
}

// Docked, games at 50 or 60 fps are doubled on a 120 Hz output. It stays until frame generation is turned off, so that
// slow scenes do not change the mode of the TV.
void FrameGeneration::update_display_rate([[maybe_unused]] bool enabled) {
#ifdef __SWITCH2__
    static bool high_rate = false;
    if (!enabled || !lsfg::session_output_120hz)
        high_rate = false;
    else if (pacer.HighRateSource())
        high_rate = true;
    if (nx2DisplaySetFrameGeneration(high_rate))
        nx2DisplayReapply();
    pacer.SetRefreshRate(nx2DisplayRefreshRate());
#endif
}

Image *FrameGeneration::begin_frame(uint32_t width, uint32_t height) {
    const bool enabled = lsfg::is_enabled();
    if (!enabled || !lsfg::session_failed.load(std::memory_order_relaxed))
        failed = false;
    update_display_rate(enabled && !failed);
    if (!enabled) {
        // keep compiling for the next time
        if (is_preparing)
            update_shaders();
        destroy();
        return nullptr;
    }

    if (!failed)
        update_shaders();
    if (generator && (display.width != width || display.height != height))
        destroy();
    if (!failed && !generator && !shader_directory.empty()) {
        Deko3DLSFG::Services services;
        services.device = state.device;
        services.scratchPerWarp = PER_WARP_SCRATCH_SIZE;
        services.allocate = [device = state.device](uint32_t bytes, uint32_t flags, const char *) {
            const uint32_t size = align(bytes, static_cast<uint32_t>(DK_MEMBLOCK_ALIGNMENT));
            if (!has_memory(size))
                return dk::UniqueMemBlock{};
            dk::UniqueMemBlock block{ dk::MemBlockMaker{ device, size }.setFlags(gpu_only_flags(flags)).create() };
            if (is_gpu_only(flags))
                flush_gpu_only(block);
            return block;
        };
        // the generator is only destroyed when the GPU is idle
        services.retire = [](dk::UniqueMemBlock) {};
        services.log = [](const std::string &message) { LOG_INFO("{}", message); };
        generator = Deko3DLSFG::CreateFrameGenerator(std::move(services), lsfg::session_config, shader_directory, width, height);
        if (!generator || !generator->InputImage()) {
            LOG_ERROR("LSFG: the frame generator could not be created at {}x{}", width, height);
            destroy();
            failed = true;
        }
    }
    if (failed) {
        lsfg::session_failed = true;
        destroy();
        return nullptr;
    }
    if (!generator)
        return nullptr;
    const DkImage *const input = generator->InputImage();
    if (!input)
        return nullptr;
    display_input = input;
    display.handle = *input;
    display.format = DkImageFormat_RGBA8_Unorm;
    display.width = width;
    display.height = height;
    return &display;
}

void FrameGeneration::observe_frame() {
    generating = false;
    // measure the speed of the game for when it is turned on
    if (lsfg::is_session_prepared())
        pacer.Observe(now_ns(), lsfg::is_enabled(), false);
}

const DkImage *FrameGeneration::generate(bool new_frame) {
    // repeated frames say nothing about the speed of the game
    if (!new_frame) {
        generating = false;
        return nullptr;
    }

    const auto decision = pacer.Observe(now_ns(), true, true);
    if (decision.reset)
        generator->Reset();
    generating = decision.generate;
    if (!decision.generate)
        return nullptr;

    if (!display_input)
        return nullptr;
    const bool generated = generator->Generate(state.cmd, *display_input, display.width, display.height);
    // it binds its own descriptor tables and state
    state.bind_descriptor_tables();
    state.queue_state_generation++;
    if (generator->Failed()) {
        lsfg::session_failed = true;
        failed = true;
        generating = false;
    }
    return generated ? generator->GeneratedImage() : nullptr;
}

void FrameGeneration::count_generated() {
    state.generated_frames.fetch_add(1, std::memory_order_relaxed);
}

void FrameGeneration::destroy() {
    generating = false;
    if (!generator && !display_input)
        return;

    state.wait_idle();
    generator.reset();
    display = {};
    display_input = nullptr;
    pacer.Reset();
}

void FrameGeneration::cleanup() {
    destroy();
    update_display_rate(false);
    if (is_preparing) {
        cancel_preparation = true;
        pthread_join(preparation_thread, nullptr);
        is_preparing = false;
    }
    shader_directory.clear();
    failed = false;
}

} // namespace renderer::deko3d
