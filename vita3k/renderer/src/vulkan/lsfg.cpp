// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <renderer/SwitchLSFGScheduler.h>
#include <renderer/lsfg_config.h>
#include <renderer/lsfg_file.h>
#include <renderer/vulkan/lsfg.h>
#include <renderer/vulkan/state.h>

#include <dialog/state.h>
#include <util/log.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "lsfg_bridge.h"

#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif

#ifdef __SWITCH__
extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);
#endif

namespace renderer::vulkan::lsfg {
namespace {

#ifdef __SWITCH2__
constexpr const char *PIPELINE_CACHE_PATH = VITA3K_SWITCH_SD_DIR "cache/lsfg-vk-pipeline-cache-nx2.bin";
#else
constexpr const char *PIPELINE_CACHE_PATH = VITA3K_SWITCH_SD_DIR "cache/lsfg-vk-pipeline-cache.bin";
#endif

struct SessionState {
    std::mutex mutex;
    std::atomic_bool prepared{ false };
    std::atomic_bool available{ false };
    std::atomic_bool enabled{ false };
    std::atomic_bool high_rate_passthrough{ false };
    std::atomic_bool reset_requested{ false };

    bool initialization_attempted = false;
    std::string status = "Disabled in Settings";

    VKState *state = nullptr;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    LsfgNxRuntime *runtime = nullptr;

    uint32_t runtime_capacity = 0;
    float runtime_flow_scale = 0.0f;
    bool runtime_performance = true;
    bool runtime_lsfg4 = false;
    bool runtime_fp16 = false;

    bool generated_last = false;
    bool high_refresh_requested = false;
    SwitchLSFGScheduler scheduler;
};

SessionState s_state;

double monotonic_sec() {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    return static_cast<double>(ns) * 1e-9;
}

uint32_t current_refresh_hz() {
#ifdef __SWITCH2__
    return static_cast<uint32_t>(std::max(60, nx2DisplayRefreshRate()));
#else
    return 60u;
#endif
}

void destroy_runtime_locked() {
    if (!s_state.runtime)
        return;

    lsfg_nx_destroy(s_state.runtime);
    s_state.runtime = nullptr;
    s_state.runtime_capacity = 0;
}

void disable_session_locked(const char *reason) {
    destroy_runtime_locked();
    s_state.enabled.store(false, std::memory_order_release);
    s_state.available.store(false, std::memory_order_release);
    s_state.prepared.store(false, std::memory_order_release);
    s_state.high_rate_passthrough.store(false, std::memory_order_release);
    s_state.initialization_attempted = false;
    s_state.generated_last = false;
    s_state.scheduler.Reset();
    s_state.status = reason && *reason ? reason : "Frame generation is unavailable";
}

vk::Result present_normally(VKState &state, const vk::PresentInfoKHR &present_info) {
    return state.general_queue.presentKHR(&present_info);
}

// Docked 120 Hz while LSFG runs for a 50/60 FPS game; held until LSFG is off so a slowdown can't flip the TV mode.
// True when the refresh rate changed.
bool request_high_refresh_locked(bool request, bool output_120hz) {
#ifdef __SWITCH2__
    request = request && output_120hz;
    if (s_state.high_refresh_requested == request)
        return false;
    s_state.high_refresh_requested = request;
    const bool changed = nx2DisplaySetFrameGeneration(request);
    if (changed)
        nx2DisplayReapply();
    return changed;
#else
    (void)request;
    (void)output_120hz;
    return false;
#endif
}

bool ensure_runtime_locked(VKState &state, VkQueue queue, const lsfg_config::RuntimeOptions &opts, uint32_t capacity) {
#ifdef __SWITCH2__
    const bool allow_fp16 = opts.use_fp16 && state.support_float16;
#else
    const bool allow_fp16 = false;
#endif
    const float flow_scale = lsfg_config::clamp_flow_scale(opts.flow_scale);

    if (s_state.runtime
        && (s_state.runtime_capacity != capacity
            || s_state.runtime_flow_scale != flow_scale
            || s_state.runtime_performance != opts.performance_mode
            || s_state.runtime_lsfg4 != opts.lsfg4
            || s_state.runtime_fp16 != allow_fp16)) {
        destroy_runtime_locked();
        s_state.initialization_attempted = false;
    }
    if (s_state.runtime)
        return true;
    if (s_state.initialization_attempted || s_state.state != &state || s_state.images.size() < 3)
        return false;

    s_state.initialization_attempted = true;
    const LsfgNxCreateInfo create_info{
        .instance = static_cast<VkInstance>(state.instance),
        .physical_device = static_cast<VkPhysicalDevice>(state.physical_device),
        .device = static_cast<VkDevice>(state.device),
        .queue = queue,
        .queue_family_index = state.general_family_index,
        .get_instance_proc_addr = &::vk_icdGetInstanceProcAddr,
        .swapchain = s_state.swapchain,
        .extent = s_state.extent,
        .swapchain_images = s_state.images.data(),
        .swapchain_image_count = static_cast<uint32_t>(s_state.images.size()),
        .shader_dll_path = lsfg_file::path(),
        .pipeline_cache_path = PIPELINE_CACHE_PATH,
        .flow_scale = flow_scale,
        .performance_mode = opts.performance_mode,
        .max_generated_frames = capacity,
        .allow_fp16 = allow_fp16,
        .allow_lsfg4 = opts.lsfg4,
    };
    s_state.runtime = lsfg_nx_create(&create_info);
    if (!s_state.runtime) {
        LOG_ERROR("LSFG: initialization failed");
        s_state.enabled.store(false, std::memory_order_release);
        s_state.available.store(false, std::memory_order_release);
        s_state.status = "LSFG initialization failed";
        return false;
    }
    s_state.runtime_capacity = capacity;
    s_state.runtime_flow_scale = flow_scale;
    s_state.runtime_performance = opts.performance_mode;
    s_state.runtime_lsfg4 = opts.lsfg4;
    s_state.runtime_fp16 = allow_fp16;
    LOG_INFO("LSFG: lsfg-vk ready at {}x{} (cap {}x, flow {}, {}, {})",
        s_state.extent.width, s_state.extent.height, capacity + 1u, flow_scale,
        opts.performance_mode ? "performance" : "quality", allow_fp16 ? "fp16" : "fp32");
    return true;
}

} // namespace

bool is_dll_installed() {
    return lsfg_file::is_installed();
}

void begin_session(bool prepare, bool start_on, float flow_scale, bool performance_mode, bool output_120hz) {
    std::lock_guard lock{ s_state.mutex };

    destroy_runtime_locked();
    s_state.prepared.store(false, std::memory_order_release);
    s_state.available.store(false, std::memory_order_release);
    s_state.enabled.store(false, std::memory_order_release);
    s_state.high_rate_passthrough.store(false, std::memory_order_release);
    s_state.reset_requested.store(false, std::memory_order_release);
    s_state.initialization_attempted = false;
    s_state.swapchain = VK_NULL_HANDLE;
    s_state.extent = {};
    s_state.images.clear();
    s_state.state = nullptr;
    s_state.generated_last = false;
    s_state.high_refresh_requested = false;
    s_state.scheduler.Reset();

    if (!lsfg_config::is_configured()) {
        lsfg_config::set_options(SwitchLSFGMode::Adaptive, 2, 0, flow_scale, performance_mode, output_120hz, false, false);
    }

    if (!prepare) {
        s_state.status = "Disabled in Settings";
        return;
    }
    if (!is_dll_installed()) {
        s_state.status = "Lossless.dll is missing";
        return;
    }

    s_state.prepared.store(true, std::memory_order_release);
    s_state.enabled.store(start_on, std::memory_order_release);
    s_state.status = start_on ? "Prepared; on once the game's screen is up"
                              : "Prepared; enable it from the in-game quick menu";
}

void end_session() {
    std::lock_guard lock{ s_state.mutex };
    request_high_refresh_locked(false, false);
    destroy_runtime_locked();
    s_state.enabled.store(false, std::memory_order_release);
    s_state.available.store(false, std::memory_order_release);
    s_state.prepared.store(false, std::memory_order_release);
    s_state.high_rate_passthrough.store(false, std::memory_order_release);
    s_state.reset_requested.store(false, std::memory_order_release);
    s_state.initialization_attempted = false;
    s_state.swapchain = VK_NULL_HANDLE;
    s_state.extent = {};
    s_state.images.clear();
    s_state.state = nullptr;
    s_state.generated_last = false;
    s_state.scheduler.Reset();
    s_state.status = "Disabled in Settings";
}

bool is_session_prepared() {
    return s_state.prepared.load(std::memory_order_acquire);
}

void disable_session(const char *reason) {
    std::lock_guard lock{ s_state.mutex };
    disable_session_locked(reason);
}

bool register_swapchain(VKState &state, vk::SwapchainKHR swapchain,
    vk::Extent2D extent, const std::vector<vk::Image> &images) {
    std::lock_guard lock{ s_state.mutex };
    destroy_runtime_locked();
    s_state.initialization_attempted = false;
    s_state.available.store(false, std::memory_order_release);
    s_state.high_rate_passthrough.store(false, std::memory_order_release);
    s_state.swapchain = VK_NULL_HANDLE;
    s_state.images.clear();
    s_state.generated_last = false;
    s_state.scheduler.Reset();

    if (!s_state.prepared.load(std::memory_order_acquire))
        return false;
    if (!state.device || !state.general_queue || !swapchain || extent.width == 0
        || extent.height == 0 || images.size() < 3) {
        disable_session_locked("The Vulkan swapchain is not compatible with LSFG");
        return false;
    }
    s_state.state = &state;
    s_state.swapchain = static_cast<VkSwapchainKHR>(swapchain);
    s_state.extent = static_cast<VkExtent2D>(extent);
    s_state.images.reserve(images.size());
    for (vk::Image image : images)
        s_state.images.push_back(static_cast<VkImage>(image));
    s_state.available.store(true, std::memory_order_release);
    s_state.status = s_state.enabled.load(std::memory_order_acquire)
        ? "Available; frame generation will resume"
        : "Available; currently Off";
    return true;
}

void unregister_swapchain() {
    std::lock_guard lock{ s_state.mutex };
    destroy_runtime_locked();
    s_state.available.store(false, std::memory_order_release);
    s_state.high_rate_passthrough.store(false, std::memory_order_release);
    s_state.initialization_attempted = false;
    s_state.swapchain = VK_NULL_HANDLE;
    s_state.extent = {};
    s_state.images.clear();
    s_state.state = nullptr;
    s_state.generated_last = false;
    s_state.scheduler.Reset();
    if (s_state.prepared.load(std::memory_order_acquire))
        s_state.status = "Waiting for the Vulkan swapchain";
}

vk::Result present(VKState &state, const vk::PresentInfoKHR &present_info) {
    bool dialog_running = false;
    if (state.common_dialog) {
        std::lock_guard dialog_lock{ state.common_dialog->mutex };
        dialog_running = state.common_dialog->type != NO_DIALOG
            && state.common_dialog->status == SCE_COMMON_DIALOG_STATUS_RUNNING;
    }

    std::lock_guard lock{ s_state.mutex };

    const VkQueue queue = static_cast<VkQueue>(state.general_queue);
    const VkPresentInfoKHR &raw_present_info = *reinterpret_cast<const VkPresentInfoKHR *>(&present_info);
    const bool generated_last = std::exchange(s_state.generated_last, false);

    const bool compatible = s_state.available.load(std::memory_order_acquire)
        && s_state.state == &state
        && raw_present_info.swapchainCount == 1 && raw_present_info.pSwapchains
        && raw_present_info.pSwapchains[0] == s_state.swapchain;

    const bool enabled = s_state.enabled.load(std::memory_order_acquire);
    const auto opts = lsfg_config::get_options();
    const bool reset_session = s_state.reset_requested.exchange(false, std::memory_order_acq_rel);

    if (compatible && dialog_running) {
        destroy_runtime_locked();
        s_state.initialization_attempted = false;
        s_state.scheduler.Reset();
        s_state.high_rate_passthrough.store(false, std::memory_order_release);
        if (enabled)
            s_state.status = "LSFG paused for system dialog";
        return present_normally(state, present_info);
    }

    if (!compatible) {
        if (!enabled)
            request_high_refresh_locked(false, false);
        s_state.high_rate_passthrough.store(false, std::memory_order_release);
        return present_normally(state, present_info);
    }

    const uint32_t display_hz = current_refresh_hz();
    SwitchLSFGSchedulerConfig sched_cfg;
    sched_cfg.mode = opts.mode;
    sched_cfg.multiplier = opts.multiplier;
    sched_cfg.targetFps = opts.target_fps;
    sched_cfg.displayRefreshHz = display_hz;
    s_state.scheduler.Configure(sched_cfg);

    const bool paused = state.paused.load(std::memory_order_relaxed);
    const bool active = enabled && !paused;
    const bool new_frame = state.last_present_is_new_frame;
    const SwitchLSFGFramePlan plan = s_state.scheduler.Evaluate(monotonic_sec(), active, new_frame, 0u, reset_session);

    // The new 120 Hz mode can resize the window: start/run the runtime once the swapchain follows.
    if (!enabled || !opts.output_120hz) {
        request_high_refresh_locked(false, false);
    } else if (active && plan.smoothedSourceFps >= 44.0f) {
        if (request_high_refresh_locked(true, true))
            return present_normally(state, present_info);
    }

    if (!active) {
        s_state.high_rate_passthrough.store(false, std::memory_order_release);
        if (!enabled && s_state.runtime) {
            destroy_runtime_locked();
            s_state.initialization_attempted = false;
            if (s_state.available.load(std::memory_order_acquire))
                s_state.status = "Available; currently Off";
        } else if (enabled && paused) {
            s_state.status = "LSFG paused";
        }
        return present_normally(state, present_info);
    }

    if ((plan.highRatePassthrough && !plan.updateHistory) || !plan.updateHistory) {
        s_state.high_rate_passthrough.store(plan.highRatePassthrough, std::memory_order_release);
        s_state.status = plan.highRatePassthrough ? "Frame generation On (native rate)"
                                                  : "Measuring the game's native frame rate";
        return present_normally(state, present_info);
    }

    s_state.high_rate_passthrough.store(plan.highRatePassthrough, std::memory_order_release);
    const uint32_t capacity = SwitchLSFGScheduler::RequiredGeneratedCapacity(sched_cfg);
    const bool fresh_runtime = !s_state.runtime;
    if (!ensure_runtime_locked(state, queue, opts, capacity)) {
        // Creation did not consume the render-finished semaphore.
        return present_normally(state, present_info);
    }
    if (!fresh_runtime && (!generated_last || plan.resetHistory))
        lsfg_nx_reset_history(s_state.runtime);

    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    uint32_t generated_presented = 0u;
    if (!lsfg_nx_present(s_state.runtime, queue, &raw_present_info,
            plan.count > 0u ? plan.timestamps.data() : nullptr, plan.count, &generated_presented, &result)) {
        LOG_ERROR("LSFG: the bridge rejected the swapchain");
        s_state.status = "LSFG rejected the active swapchain";
        s_state.enabled.store(false, std::memory_order_release);
        s_state.available.store(false, std::memory_order_release);
        destroy_runtime_locked();
        return present_normally(state, present_info);
    }

    if (generated_presented > 0u && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)) {
        state.generated_frames.fetch_add(generated_presented, std::memory_order_relaxed);
        state.record_saltynx_generated(generated_presented);
    }

    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        LOG_ERROR("LSFG: presentation failed ({})", vk::to_string(static_cast<vk::Result>(result)));
        s_state.status = "LSFG presentation failed; recreating the swapchain";
        s_state.enabled.store(false, std::memory_order_release);
        s_state.available.store(false, std::memory_order_release);
        destroy_runtime_locked();
        if (result == VK_ERROR_INITIALIZATION_FAILED)
            result = VK_ERROR_OUT_OF_DATE_KHR;
        return static_cast<vk::Result>(result);
    }

    s_state.status = opts.mode == SwitchLSFGMode::Fixed ? "Frame generation On (Fixed)"
                                                        : "Frame generation On (Adaptive)";
    s_state.generated_last = true;
    return static_cast<vk::Result>(result);
}

bool is_available() {
    return s_state.available.load(std::memory_order_acquire);
}

bool is_enabled() {
    return s_state.enabled.load(std::memory_order_acquire);
}

bool is_high_rate_passthrough() {
    return s_state.enabled.load(std::memory_order_acquire) && s_state.high_rate_passthrough.load(std::memory_order_acquire);
}

bool request_enabled(bool enabled) {
    std::lock_guard lock{ s_state.mutex };
    if (enabled && (!s_state.prepared.load(std::memory_order_acquire)
                    || !s_state.available.load(std::memory_order_acquire))) {
        return false;
    }

    s_state.enabled.store(enabled, std::memory_order_release);
    s_state.reset_requested.store(true, std::memory_order_release);
    if (!enabled)
        request_high_refresh_locked(false, false);
    s_state.status = enabled ? "Measuring the game's native frame rate"
                             : "Available; currently Off";
    return true;
}

std::string get_status() {
    std::lock_guard lock{ s_state.mutex };
    return s_state.status;
}

} // namespace renderer::vulkan::lsfg
