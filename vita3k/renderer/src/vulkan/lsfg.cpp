// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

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
#include <vector>

#include "lsfg_bridge.h"

#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif

#ifdef __SWITCH__
extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);
#endif

namespace renderer::vulkan::lsfg
{
namespace
{
struct SessionState
{
  std::mutex mutex;
  std::atomic_bool prepared{false};
  std::atomic_bool available{false};
  std::atomic_bool enabled{false};

  bool initialization_attempted = false;
  std::string status = "Disabled in the launcher";

  float flow_scale = 0.25f;
  bool performance_mode = true;
  VKState* state = nullptr;

  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkExtent2D extent{};
  std::vector<VkImage> images;
  LsfgNxRuntime* runtime = nullptr;
  // the runtime's presents: it shows a generated frame before each one but the first
  std::uint64_t runtime_presents = 0;

  std::uint64_t last_source_present_ns = 0;
  double source_interval_ns = 0.0;
  unsigned source_samples = 0;
  unsigned high_fps_slow_samples = 0;
  bool previous_requested = false;
  std::atomic_int rate_decision{-1};
  bool high_refresh_requested = false;
  bool output_120hz = false;
};

SessionState s_state;

void DestroyRuntimeLocked()
{
  if (!s_state.runtime)
    return;

  lsfg_nx_destroy(s_state.runtime);
  s_state.runtime = nullptr;
}

void DisableSessionLocked(const char* reason)
{
  DestroyRuntimeLocked();
  s_state.enabled.store(false, std::memory_order_release);
  s_state.available.store(false, std::memory_order_release);
  s_state.prepared.store(false, std::memory_order_release);
  s_state.initialization_attempted = false;
  s_state.status = reason && *reason ? reason : "Frame generation is unavailable";
}

vk::Result PresentNormally(VKState& state, const vk::PresentInfoKHR& present_info)
{
  return state.general_queue.presentKHR(&present_info);
}

void ResetRateTrackingLocked()
{
  s_state.last_source_present_ns = 0;
  s_state.source_interval_ns = 0.0;
  s_state.source_samples = 0;
  s_state.high_fps_slow_samples = 0;
  s_state.previous_requested = false;
  s_state.rate_decision = -1;
}

std::uint64_t ObserveSourcePresentLocked()
{
  const std::uint64_t now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  std::uint64_t interval = 0;
  if (s_state.last_source_present_ns != 0 && now > s_state.last_source_present_ns)
  {
    interval = now - s_state.last_source_present_ns;
    if (interval >= 4'000'000 && interval <= 100'000'000)
    {
      if (s_state.source_samples == 0)
        s_state.source_interval_ns = static_cast<double>(interval);
      else
        s_state.source_interval_ns =
            s_state.source_interval_ns * 0.875 + static_cast<double>(interval) * 0.125;
      if (s_state.source_samples < 120)
        ++s_state.source_samples;
    }
    else
    {
      interval = 0;
    }
  }
  s_state.last_source_present_ns = now;
  return interval;
}

bool SourceIsHighRateLocked()
{
  return s_state.source_samples >= 8 && s_state.source_interval_ns > 0.0 &&
         s_state.source_interval_ns < 30'000'000.0;
}

// A 50/60 FPS game is doubled only on a 120 Hz display.
bool DisplayDoublesHighRateLocked()
{
#ifdef __SWITCH2__
  return nx2DisplayRefreshRate() >= 120;
#else
  return false;
#endif
}

// Docked 120 Hz while LSFG doubles a 50/60 FPS game; held until LSFG is off so a slowdown can't flip the TV mode.
// True when the refresh rate changed.
bool RequestHighRefreshLocked(bool request)
{
#ifdef __SWITCH2__
  request = request && s_state.output_120hz;
  if (s_state.high_refresh_requested == request)
    return false;
  s_state.high_refresh_requested = request;
  const bool changed = nx2DisplaySetFrameGeneration(request);
  if (changed)
    nx2DisplayReapply();
  return changed;
#else
  (void)request;
  return false;
#endif
}
}  // namespace

bool is_dll_installed()
{
  return lsfg_file::is_installed();
}

void begin_session(bool prepare, bool start_on, float flow_scale, bool performance_mode, bool output_120hz)
{
  std::lock_guard lock{s_state.mutex};

  DestroyRuntimeLocked();
  s_state.prepared.store(false, std::memory_order_release);
  s_state.available.store(false, std::memory_order_release);
  s_state.enabled.store(false, std::memory_order_release);
  s_state.initialization_attempted = false;
  s_state.swapchain = VK_NULL_HANDLE;
  s_state.extent = {};
  s_state.images.clear();
  s_state.state = nullptr;
  s_state.flow_scale = flow_scale >= 1.0f ? 1.0f : flow_scale == 0.5f ? 0.5f : 0.25f;
  s_state.performance_mode = performance_mode;
  s_state.output_120hz = output_120hz;
  ResetRateTrackingLocked();

  const bool dll_installed = is_dll_installed();
  if (!prepare)
  {
    s_state.status = "Disabled in the launcher";
    return;
  }
  if (!dll_installed)
  {
    s_state.status = "Lossless.dll is missing";
    return;
  }


  s_state.prepared.store(true, std::memory_order_release);
  // Off unless the quick menu's button turned it on for this game (from when its
  // swapchain is registered)
  s_state.enabled.store(start_on, std::memory_order_release);
  s_state.status = start_on ? "Prepared; on once the game's screen is up" :
                              "Prepared; enable it from the in-game quick menu";
}

void end_session()
{
  std::lock_guard lock{s_state.mutex};
  RequestHighRefreshLocked(false);
  DestroyRuntimeLocked();
  s_state.enabled.store(false, std::memory_order_release);
  s_state.available.store(false, std::memory_order_release);
  s_state.prepared.store(false, std::memory_order_release);
  s_state.initialization_attempted = false;
  s_state.swapchain = VK_NULL_HANDLE;
  s_state.extent = {};
  s_state.images.clear();
  s_state.state = nullptr;
  ResetRateTrackingLocked();
  s_state.status = "Disabled in the launcher";
}

bool is_session_prepared()
{
  return s_state.prepared.load(std::memory_order_acquire);
}

void disable_session(const char* reason)
{
  std::lock_guard lock{s_state.mutex};
  DisableSessionLocked(reason);
}

bool register_swapchain(VKState& state, vk::SwapchainKHR swapchain,
                        vk::Extent2D extent, const std::vector<vk::Image>& images)
{
  std::lock_guard lock{s_state.mutex};
  DestroyRuntimeLocked();
  s_state.initialization_attempted = false;
  s_state.available.store(false, std::memory_order_release);
  s_state.swapchain = VK_NULL_HANDLE;
  s_state.images.clear();

  if (!s_state.prepared.load(std::memory_order_acquire))
    return false;
  if (!state.device || !state.general_queue || !swapchain || extent.width == 0 ||
      extent.height == 0 || images.size() < 3)
  {
    DisableSessionLocked("The Vulkan swapchain is not compatible with LSFG");
    return false;
  }
  s_state.state = &state;
  s_state.swapchain = static_cast<VkSwapchainKHR>(swapchain);
  s_state.extent = static_cast<VkExtent2D>(extent);
  s_state.images.clear();
  s_state.images.reserve(images.size());
  for (vk::Image image : images)
    s_state.images.push_back(static_cast<VkImage>(image));
  ResetRateTrackingLocked();
  s_state.available.store(true, std::memory_order_release);
  s_state.status = s_state.enabled.load(std::memory_order_acquire) ?
                       "Available; frame generation will resume" :
                       "Available; currently Off";
  return true;
}

void unregister_swapchain()
{
  std::lock_guard lock{s_state.mutex};
  DestroyRuntimeLocked();
  s_state.available.store(false, std::memory_order_release);
  s_state.initialization_attempted = false;
  s_state.swapchain = VK_NULL_HANDLE;
  s_state.extent = {};
  s_state.images.clear();
  s_state.state = nullptr;
  ResetRateTrackingLocked();
  if (s_state.prepared.load(std::memory_order_acquire))
    s_state.status = "Waiting for the Vulkan swapchain";
}

vk::Result present(VKState& state, const vk::PresentInfoKHR& present_info)
{
  bool dialog_running = false;
  if (state.common_dialog)
  {
    std::lock_guard dialog_lock{state.common_dialog->mutex};
    dialog_running = state.common_dialog->type != NO_DIALOG &&
                     state.common_dialog->status == SCE_COMMON_DIALOG_STATUS_RUNNING;
  }

  std::lock_guard lock{s_state.mutex};

  const VkQueue queue = static_cast<VkQueue>(state.general_queue);
  const VkPresentInfoKHR& raw_present_info =
      *reinterpret_cast<const VkPresentInfoKHR*>(&present_info);

  const bool enabled = s_state.enabled.load(std::memory_order_acquire);
  const bool compatible = s_state.available.load(std::memory_order_acquire) &&
                          s_state.state == &state &&
                          raw_present_info.swapchainCount == 1 && raw_present_info.pSwapchains &&
                          raw_present_info.pSwapchains[0] == s_state.swapchain;

  if (compatible && dialog_running)
  {
    DestroyRuntimeLocked();
    s_state.initialization_attempted = false;
    ResetRateTrackingLocked();
    if (enabled)
      s_state.status = "LSFG paused for system dialog";
    return PresentNormally(state, present_info);
  }

  std::uint64_t source_interval = 0;
  if (compatible && (!enabled || s_state.rate_decision != 0))
    source_interval = ObserveSourcePresentLocked();

  if (compatible && enabled != s_state.previous_requested)
  {
    if (enabled)
    {
      s_state.rate_decision = s_state.source_samples >= 8 ?
                                  (SourceIsHighRateLocked() ? 1 : 0) :
                                  -1;
      s_state.high_fps_slow_samples = 0;
    }
    else
    {
      ResetRateTrackingLocked();
    }
    s_state.previous_requested = enabled;
  }

  if (!enabled || !compatible)
  {
    if (!enabled)
      RequestHighRefreshLocked(false);
    if (!enabled && s_state.runtime)
    {
      DestroyRuntimeLocked();
      s_state.initialization_attempted = false;
      if (s_state.available.load(std::memory_order_acquire))
        s_state.status = "Available; currently Off";
    }
    return PresentNormally(state, present_info);
  }

  if (s_state.rate_decision < 0 && s_state.source_samples >= 8)
    s_state.rate_decision = SourceIsHighRateLocked() ? 1 : 0;

  // The new mode can resize the window: start the runtime once the swapchain follows.
  if (s_state.rate_decision == 1 && RequestHighRefreshLocked(true))
    return PresentNormally(state, present_info);

  if (s_state.rate_decision == 1 && !DisplayDoublesHighRateLocked())
  {
    s_state.status = "Frame generation On (native 50/60 FPS protected)";
    if (source_interval >= 31'500'000)
      ++s_state.high_fps_slow_samples;
    else if (source_interval != 0)
      s_state.high_fps_slow_samples = 0;

    if (s_state.high_fps_slow_samples < 16)
      return PresentNormally(state, present_info);

    s_state.rate_decision = 0;
    s_state.high_fps_slow_samples = 0;
  }

  if (s_state.rate_decision < 0)
  {
    s_state.status = "Measuring the game's native frame rate";
    return PresentNormally(state, present_info);
  }

  if (!s_state.runtime)
  {
    if (s_state.initialization_attempted || s_state.state != &state)
    {
      s_state.enabled.store(false, std::memory_order_release);
      return PresentNormally(state, present_info);
    }
    s_state.initialization_attempted = true;

    float flow_scale = s_state.flow_scale;
    if (flow_scale != 0.25f && flow_scale != 0.5f && flow_scale != 1.0f)
      flow_scale = 0.25f;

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
        .swapchain_image_count = static_cast<std::uint32_t>(s_state.images.size()),
        .shader_dll_path = lsfg_file::path(),
        .flow_scale = flow_scale,
        .performance_mode = s_state.performance_mode,
    };
    s_state.runtime = lsfg_nx_create(&create_info);
    s_state.runtime_presents = 0;
    if (!s_state.runtime)
    {
      LOG_ERROR("LSFG: initialization failed");
      s_state.enabled.store(false, std::memory_order_release);
      s_state.available.store(false, std::memory_order_release);
      s_state.status = "LSFG initialization failed";
      // Creation did not consume the render-finished semaphore.
      return PresentNormally(state, present_info);
    }
    s_state.status = "Frame generation On";
  }

  VkResult result = VK_ERROR_INITIALIZATION_FAILED;
  if (!lsfg_nx_present(s_state.runtime, queue, &raw_present_info, &result))
  {
    LOG_ERROR("LSFG: the bridge rejected the swapchain");
    s_state.status = "LSFG rejected the active swapchain";
    s_state.enabled.store(false, std::memory_order_release);
    s_state.available.store(false, std::memory_order_release);
    DestroyRuntimeLocked();
    // The bridge did not consume this presentation.
    return PresentNormally(state, present_info);
  }

  // for the performance overlay
  if (s_state.runtime_presents++ > 0 && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR))
    state.generated_frames.fetch_add(1, std::memory_order_relaxed);

  if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
  {
    LOG_ERROR("LSFG: presentation failed ({})", vk::to_string(static_cast<vk::Result>(result)));
    s_state.status = "LSFG presentation failed; recreating the swapchain";
    s_state.enabled.store(false, std::memory_order_release);
    s_state.available.store(false, std::memory_order_release);
    DestroyRuntimeLocked();
  }
  return static_cast<vk::Result>(result);
}

bool is_available()
{
  return s_state.available.load(std::memory_order_acquire);
}

bool is_enabled()
{
  return s_state.enabled.load(std::memory_order_acquire);
}

bool request_enabled(bool enabled)
{
  std::lock_guard lock{s_state.mutex};
  if (enabled && (!s_state.prepared.load(std::memory_order_acquire) ||
                  !s_state.available.load(std::memory_order_acquire)))
  {
    return false;
  }

  s_state.enabled.store(enabled, std::memory_order_release);
  if (!enabled)
    RequestHighRefreshLocked(false);
  s_state.status = enabled ? "Measuring the game's native frame rate" :
                             "Available; currently Off";
  return true;
}

std::string get_status()
{
  std::lock_guard lock{s_state.mutex};
  return s_state.status;
}
} // namespace renderer::vulkan::lsfg
