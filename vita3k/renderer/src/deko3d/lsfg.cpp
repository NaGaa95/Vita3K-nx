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
#include <renderer/lsfg_config.h>
#include <renderer/lsfg_file.h>

#include <util/align.h>
#include <util/log.h>
#include <util/private_heap.h>
#include <util/switch_thread.h>

#include <switch.h>
#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif

#include <algorithm>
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
// the setup failed, until it is requested again or settings change
static std::atomic<bool> session_failed{ false };
static std::atomic<bool> session_preparing{ false };
static std::atomic<bool> session_high_rate{ false };

static void set_runtime_status(bool preparing, bool high_rate) {
    session_preparing.store(preparing, std::memory_order_release);
    session_high_rate.store(high_rate, std::memory_order_release);
}

void begin_session(bool prepare, bool start_on, float flow_scale, bool performance_mode, bool output_120hz) {
    end_session();
    if (!lsfg_config::is_configured()) {
        lsfg_config::set_options(SwitchLSFGMode::Adaptive, 2, 0, flow_scale, performance_mode, output_120hz, false, false);
    }
    if (!prepare)
        return;

    if (!lsfg_file::is_installed()) {
        LOG_WARN("LSFG: {} is missing", lsfg_file::SHARED_PATH);
        return;
    }
    session_prepared.store(true, std::memory_order_release);
    // Off unless the quick menu's button or settings turned it on for this game
    session_enabled.store(start_on, std::memory_order_release);
}

void end_session() {
    session_prepared.store(false, std::memory_order_release);
    session_enabled.store(false, std::memory_order_release);
    session_failed.store(false, std::memory_order_release);
    session_preparing.store(false, std::memory_order_release);
    session_high_rate.store(false, std::memory_order_release);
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

bool is_preparing() {
    return session_preparing.load(std::memory_order_acquire);
}

bool is_high_rate_passthrough() {
    return is_enabled() && session_high_rate.load(std::memory_order_acquire);
}

bool request_enabled(bool enabled) {
    if (!is_session_prepared())
        return false;
    session_failed.store(false, std::memory_order_release);
    session_enabled.store(enabled, std::memory_order_release);
    return true;
}

} // namespace lsfg

namespace {
// the shader compiler (uam / uam2rt) needs a deep stack
constexpr size_t PREPARATION_STACK_SIZE = 4 * 1024 * 1024;

uint32_t shader_cache_slot(bool performance, bool fp16, bool lsfg4) {
    return (performance ? 1u : 0u) | (fp16 ? 2u : 0u) | (lsfg4 ? 4u : 0u);
}

unsigned flow_denominator(float flow_scale) {
    return flow_scale >= 1.0f ? 1u : flow_scale >= 0.5f ? 2u
                                                        : 4u;
}
} // namespace

double FrameGeneration::now_sec() {
    return static_cast<double>(armTicksToNs(armGetSystemTick())) * 1e-9;
}

uint32_t FrameGeneration::current_refresh_hz() {
#ifdef __SWITCH2__
    return static_cast<uint32_t>(std::max(60, nx2DisplayRefreshRate()));
#else
    return 60u;
#endif
}

void *FrameGeneration::prepare(void *self) {
    FrameGeneration &generation = *static_cast<FrameGeneration *>(self);
    switch_pin_to_app_cores("LSFG shader thread");
    svcSetThreadPriority(CUR_THREAD_HANDLE, 63);
    const private_heap::ThreadHeap heap;
    generation.prepared = Deko3DLSFG::PrepareShaders(generation.preparation_performance,
        generation.preparation_fp16, generation.preparation_lsfg4, generation.cancel_preparation, lsfg_file::path(),
        lsfg::CACHE_PATH);
    generation.preparation_done.store(true, std::memory_order_release);
    return nullptr;
}

void FrameGeneration::prewarm() {
    if (!lsfg::is_session_prepared())
        return;
    const auto opts = lsfg_config::get_options();
    active_config.performance = opts.performance_mode;
    active_config.flowDenominator = flow_denominator(opts.flow_scale);
#ifdef __SWITCH2__
    active_req_fp16 = opts.use_fp16;
#else
    active_req_fp16 = false;
#endif
    active_req_lsfg4 = opts.lsfg4;
    update_shaders(active_config.performance, active_req_fp16, active_req_lsfg4, lsfg::is_enabled());
}

void FrameGeneration::update_shaders(bool performance, bool request_fp16, bool request_lsfg4, bool enabled) {
#ifndef __SWITCH2__
    request_fp16 = false;
#endif
    if (is_preparing && preparation_done.load(std::memory_order_acquire)) {
        pthread_join(preparation_thread, nullptr);
        is_preparing = false;
        if (prepared.error.empty() && !prepared.cancelled) {
            const uint32_t finished_slot = shader_cache_slot(preparation_performance, preparation_fp16, preparation_lsfg4);
            shader_cache[finished_slot].directory = std::move(prepared.directory);
            shader_cache[finished_slot].used_fp16 = prepared.usedFp16;
            shader_cache[finished_slot].used_lsfg4 = prepared.usedLsfg4;
            LOG_INFO("LSFG: LSFG {} shaders ready in {} ({}, cache {}, dll+sha256={}ms, {}={}ms)",
                prepared.usedLsfg4 ? "4" : "3.1",
                shader_cache[finished_slot].directory,
                prepared.usedFp16 ? "fp16" : "fp32",
                prepared.cacheHit ? "HIT" : "MISS",
                prepared.readHashMs,
                prepared.cacheHit ? "load" : "compile",
                prepared.prepareMs);
        } else if (!prepared.cancelled && enabled && preparation_performance == performance && preparation_fp16 == request_fp16
            && preparation_lsfg4 == request_lsfg4) {
            LOG_ERROR("LSFG: {}", prepared.error);
            failed = true;
        }
        prepared = {};
    }

    const uint32_t slot = shader_cache_slot(performance, request_fp16, request_lsfg4);
    if (shader_directory.empty() && !shader_cache[slot].directory.empty()) {
        shader_directory = shader_cache[slot].directory;
        prepared_fp16 = shader_cache[slot].used_fp16;
        prepared_lsfg4 = shader_cache[slot].used_lsfg4;
    }

    // Pre-warm in the background whenever LSFG is prepared for this session, even if toggled off,
    // so enabling or switching variants finishes quickly without stalling gameplay.
    if (is_preparing || failed || !shader_directory.empty() || (!enabled && !lsfg::is_session_prepared()))
        return;

    LOG_INFO("LSFG: preparing the shaders of Lossless.dll ({}, {})",
        performance ? "performance" : "quality", request_fp16 ? "fp16" : "fp32");
    preparation_performance = performance;
    preparation_fp16 = request_fp16;
    preparation_lsfg4 = request_lsfg4;
    cancel_preparation.store(false, std::memory_order_release);
    preparation_done.store(false, std::memory_order_release);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, PREPARATION_STACK_SIZE);
    const int error = pthread_create(&preparation_thread, &attributes, prepare, this);
    pthread_attr_destroy(&attributes);
    is_preparing = error == 0;
    if (error) {
        LOG_ERROR("LSFG: could not start the thread that prepares the shaders ({})", error);
        if (enabled)
            failed = true;
    }
}

// Docked, games at 50 or 60 fps are doubled on a 120 Hz output. It stays until frame generation is turned off, so that
// slow scenes do not change the mode of the TV.
void FrameGeneration::update_display_rate([[maybe_unused]] bool enabled, [[maybe_unused]] bool output_120hz) {
#ifdef __SWITCH2__
    if (!enabled || !output_120hz) {
        high_refresh_requested = false;
    } else if (scheduler.SmoothedIntervalSec() > 0.0 && (1.0 / scheduler.SmoothedIntervalSec()) >= 44.0) {
        high_refresh_requested = true;
    }
    if (nx2DisplaySetFrameGeneration(high_refresh_requested))
        nx2DisplayReapply();
#endif
}

Image *FrameGeneration::begin_frame(uint32_t width, uint32_t height) {
    const auto opts = lsfg_config::get_options();
    const uint32_t display_hz = current_refresh_hz();
    SwitchLSFGSchedulerConfig sched_cfg;
    sched_cfg.mode = opts.mode;
    sched_cfg.multiplier = opts.multiplier;
    sched_cfg.targetFps = opts.target_fps;
    sched_cfg.displayRefreshHz = display_hz;
    scheduler.Configure(sched_cfg);

#ifdef __SWITCH2__
    const bool req_fp16 = opts.use_fp16;
#else
    const bool req_fp16 = false;
#endif
    Deko3DLSFG::Config desired;
    desired.performance = opts.performance_mode;
    desired.flowDenominator = flow_denominator(opts.flow_scale);
    desired.generatedFrames = SwitchLSFGScheduler::RequiredGeneratedCapacity(sched_cfg);
    desired.useFp16 = prepared_fp16;
    desired.lsfg4 = prepared_lsfg4;

    const bool enabled = lsfg::is_enabled();
    const bool enabled_changed = enabled != was_enabled;
    was_enabled = enabled;
    if (!enabled || enabled_changed || !lsfg::session_failed.load(std::memory_order_relaxed))
        failed = false;

    const bool shader_opts_changed = (desired.performance != active_config.performance) || (req_fp16 != active_req_fp16)
        || (opts.lsfg4 != active_req_lsfg4);
    const bool config_changed = shader_opts_changed
        || (desired.flowDenominator != active_config.flowDenominator)
        || (desired.generatedFrames != active_config.generatedFrames)
        || (generator && (display.width != width || display.height != height));

    if (shader_opts_changed) {
        if (is_preparing
            && (preparation_performance != desired.performance || preparation_fp16 != req_fp16 || preparation_lsfg4 != opts.lsfg4))
            cancel_preparation.store(true, std::memory_order_release);
        shader_directory.clear();
        prepared_fp16 = false;
        prepared_lsfg4 = false;
        failed = false;
    }
    if (config_changed || enabled_changed)
        destroy();

    active_config = desired;
    active_req_fp16 = req_fp16;
    active_req_lsfg4 = opts.lsfg4;

    update_shaders(desired.performance, req_fp16, opts.lsfg4, enabled);
    active_config.useFp16 = prepared_fp16;
    active_config.lsfg4 = prepared_lsfg4;

    update_display_rate(enabled && !failed, opts.output_120hz);
    const bool ui_preparing = enabled && shader_directory.empty() && is_preparing;
    if (!enabled) {
        last_high_rate = false;
        lsfg::set_runtime_status(false, false);
        return nullptr;
    }

    if (failed) {
        lsfg::session_failed.store(true, std::memory_order_release);
        lsfg::set_runtime_status(false, false);
        destroy();
        return nullptr;
    }

#ifdef __SWITCH2__
    // Docked with 120 Hz mode, wait until a potential resize settles or the game is confirmed below 50/60 FPS.
    const bool low_rate_measured = (scheduler.SmoothedIntervalSec() > 0.0) && (1.0 / scheduler.SmoothedIntervalSec()) < 44.0;
    if (!generator && opts.output_120hz && display_hz < 120u && !low_rate_measured) {
        lsfg::set_runtime_status(ui_preparing, false);
        return nullptr;
    }
#endif

    if (!generator && !shader_directory.empty()) {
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
        generator = Deko3DLSFG::CreateFrameGenerator(std::move(services), active_config, shader_directory, width, height);
        if (!generator || !generator->InputImage()) {
            LOG_ERROR("LSFG: the frame generator could not be created at {}x{}", width, height);
            destroy();
            failed = true;
            lsfg::session_failed.store(true, std::memory_order_release);
            lsfg::set_runtime_status(false, false);
            return nullptr;
        }
    }

    lsfg::set_runtime_status(ui_preparing, last_high_rate);
    if (!generator)
        return nullptr;
    // Direct draw-into-history: render straight into the generator's current history slot.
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
    if (!lsfg::is_session_prepared())
        return;
    const bool active = lsfg::is_enabled() && !state.paused.load(std::memory_order_relaxed);
    (void)scheduler.Evaluate(now_sec(), active, true, 0u, false);
}

uint32_t FrameGeneration::generate(bool new_frame) {
    const bool active = lsfg::is_enabled() && !state.paused.load(std::memory_order_relaxed);
    const SwitchLSFGFramePlan plan = scheduler.Evaluate(now_sec(), active, new_frame, 0u, false);
    last_high_rate = plan.highRatePassthrough;
    lsfg::set_runtime_status(false, last_high_rate);

    if (!active || !new_frame || !generator || !display_input) {
        if (plan.resetHistory && generator)
            generator->Reset();
        generating = false;
        return 0u;
    }

    if (plan.resetHistory)
        generator->Reset();

    if ((plan.highRatePassthrough && !plan.updateHistory) || !plan.updateHistory) {
        generating = false;
        return 0u;
    }

    const uint32_t produced = generator->Generate(state.cmd, *display_input, display.width, display.height,
        plan.count > 0u ? plan.timestamps.data() : nullptr, plan.count);
    // it binds its own descriptor tables and state
    state.bind_descriptor_tables();
    state.queue_state_generation++;
    if (generator->Failed()) {
        lsfg::session_failed.store(true, std::memory_order_release);
        failed = true;
        generating = false;
        return 0u;
    }
    generating = produced > 0u;
    return produced;
}

void FrameGeneration::count_generated() {
    state.generated_frames.fetch_add(1, std::memory_order_relaxed);
    state.record_saltynx_generated(1u);
}

void FrameGeneration::destroy() {
    generating = false;
    last_high_rate = false;
    if (!generator && !display_input) {
        scheduler.Reset();
        return;
    }

    state.wait_idle();
    generator.reset();
    display = {};
    display_input = nullptr;
    scheduler.Reset();
}

void FrameGeneration::cleanup() {
    destroy();
    update_display_rate(false, false);
    if (is_preparing) {
        cancel_preparation.store(true, std::memory_order_release);
        pthread_join(preparation_thread, nullptr);
        is_preparing = false;
    }
    for (auto &entry : shader_cache) {
        entry.directory.clear();
        entry.used_fp16 = false;
        entry.used_lsfg4 = false;
    }
    shader_directory.clear();
    prepared_fp16 = false;
    prepared_lsfg4 = false;
    was_enabled = false;
    failed = false;
    lsfg::set_runtime_status(false, false);
}

} // namespace renderer::deko3d
