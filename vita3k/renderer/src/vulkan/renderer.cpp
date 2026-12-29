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

#ifdef __ANDROID__
// must be first
#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
#endif

#include <renderer/functions.h>
#include <renderer/types.h>
#include <renderer/vulkan/functions.h>
#ifdef __SWITCH__
#endif
#ifdef __SWITCH__
#include <renderer/vulkan/lsfg.h>
#endif
#include <renderer/vulkan/state.h>
#include <util/switch_thread.h>

#include <config/state.h>
#include <config/version.h>
#include <display/state.h>
#include <shader/spirv_recompiler.h>
#include <util/align.h>
#include <util/android_driver.h>
#include <util/change_hash.h>
#include <util/log.h>
#include <util/warning.h>
#include <vkutil/vkutil.h>

#include <mem/functions.h>
#include <overlay/display_manager.h>

#include <algorithm>
#include <limits>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <vector>

#ifdef __APPLE__
#include <MoltenVK/mvk_vulkan.h>
#endif

#ifdef __SWITCH__
// Enter native NVK through its ICD entry point, as the other Switch ports do.
// Mesa's public loaderless vkGetInstanceProcAddr is the Zink-facing path and
// links the lite Vulkan instance runtime, which assumes that Gallium already
// owns the GLSL type singleton. Native Vita3K does not have that owner.
extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);
// libnx cache maintenance, declared directly to keep <switch.h> macros out.
extern "C" {
void armDCacheClean(void *addr, size_t size);
void armDCacheFlush(void *addr, size_t size);
}
#endif

#ifdef __ANDROID__
#include <SDL3/SDL_system.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <util/float_to_half.h>

#ifdef USE_ADRENO_TOOLS
#include <adrenotools/bcenabler.h>
#include <adrenotools/driver.h>
#endif

#include <android/hardware_buffer.h>

typedef struct native_handle {
    int version; /* sizeof(native_handle_t) */
    int numFds; /* number of file-descriptors at &data[0] */
    int numInts; /* number of ints at &data[numFds] */
    DISABLE_CLANG_WARNING_BEGIN("-Wzero-length-array")
    int data[0]; /* numFds + numInts ints */
    DISABLE_CLANG_WARNING_END
} native_handle_t;

typedef const native_handle_t *buffer_handle_t;
// this function is exported by libandroid.so but not defined in the header
const native_handle_t *(*_AHardwareBuffer_getNativeHandle)(const AHardwareBuffer *buffer);

// functions defined in hardware_buffer.h that are dynamically load
decltype(AHardwareBuffer_allocate) *_AHardwareBuffer_allocate;
decltype(AHardwareBuffer_lock) *_AHardwareBuffer_lock;
decltype(AHardwareBuffer_unlock) *_AHardwareBuffer_unlock;
decltype(AHardwareBuffer_release) *_AHardwareBuffer_release;
#endif

#ifdef __SWITCH__
// Small enough to avoid clobbering unrelated GPU-written data when the CPU
// changes another part of the same allocation, while keeping checksum metadata
// modest (3.125% of the mapped range).
// Measured at 1024: the dirty-tracking path did get ~35% faster per frame, but
// the render thread it runs on never exceeds 35% of core 3, so none of that
// reaches the frame rate - while the coarser granularity uploaded ~30% more
// bytes per frame, competing for memory bandwidth with the guest cores that
// are the actual constraint. Kept fine-grained.
static constexpr uint32_t SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE = 256;
// A uniform buffer that runs past its mapped block declares more than the game allocated.
// The rest of the block can be most of the game's memory, so only this much is checked.
static constexpr uint32_t SWITCH_MAX_OVERSIZED_UNIFORM_BUFFER = MiB(1);
#endif

#ifdef __APPLE__
static vk::InstanceCreateFlags configure_portability_enumeration(std::vector<const char *> &extensions, bool supported) {
    std::erase_if(extensions, [](const char *name) {
        return std::string_view(name) == vk::KHRPortabilityEnumerationExtensionName;
    });
    if (!supported)
        return {};

    extensions.push_back(vk::KHRPortabilityEnumerationExtensionName);
    return vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
}
#endif

static void debug_log_message(std::string_view msg) {
    static const char *ignored_errors[] = {
        "VUID-vkCmdDrawIndexed-None-02721", // using r8g8b8a8 with non-multiple of 4 stride
        "VUID-VkImageViewCreateInfo-usage-02275", // srgb does not support the storage format
        "VUID-VkImageCreateInfo-imageCreateMaxMipLevels-02251", // srgb does not support the storage format
        "VUID-vkCmdPipelineBarrier-pDependencies-02285", // shader write -> vertex input read self-dependency, wrong error
        "VUID-vkCmdDrawIndexed-None-09003", // reading from color attachment, works on most GPUs with a general layout
        "VUID-vkCmdDrawIndexed-None-06538", // reading from color attachment
        "VUID-vkCmdDrawIndexed-None-09000", // reading from color attachment
        "VKDBGUTILWARN003", // Some Adreno warning
        "VK_FORMAT_BC", // BCn patch
        "VUID-vkCmdCopyBufferToImage-dstImage-01997" // BCn patch
    };

    bool log_error = true;
    for (auto ignored_error : ignored_errors) {
        if (msg.contains(ignored_error)) {
            log_error = false;
            break;
        }
    }

    if (log_error) {
#ifdef __SWITCH__
        LOG_ERROR("Vulkan driver: {}", msg);
#else
        LOG_ERROR("Validation layer: {}", msg);
#endif
    }
}

static vk::DebugUtilsMessengerEXT debug_messenger;
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_util_callback(
    vk::DebugUtilsMessageSeverityFlagBitsEXT message_severity,
    vk::DebugUtilsMessageTypeFlagsEXT message_type,
    const vk::DebugUtilsMessengerCallbackDataEXT *callback_data,
    void *pUserData) {
    if (message_severity >= vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning
        // for now we are not interested by performance warnings
        && (message_type & ~vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance)) {
        debug_log_message(callback_data->pMessage);
    }
#ifdef __SWITCH__
    // The driver's own lifetime diagnostics arrive at Info severity; there is
    // no validation layer here to bury them in noise.
    else if (message_severity == vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo) {
        LOG_INFO("Vulkan driver: {}", callback_data->pMessage);
    }
#endif
    return VK_FALSE;
}

static vk::DebugReportCallbackEXT debug_report;
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_report_callback(
    vk::DebugReportFlagsEXT flags,
    vk::DebugReportObjectTypeEXT objectType,
    uint64_t object,
    size_t location,
    int32_t messageCode,
    const char *layerPrefix,
    const char *message,
    void *pUserData) {
    std::string msg = fmt::format(
        "Validation layer: Vk{}:{}[0x{:X}]:I{}:L{}: {}",
        layerPrefix,
        vk::to_string(objectType),
        object,
        messageCode,
        location,
        message);

    debug_log_message(msg);

    return VK_FALSE;
}

const static std::vector<const char *> required_device_extensions = {
    vk::KHRSwapchainExtensionName,
    // needed in order to use storage buffers
    vk::KHRStorageBufferStorageClassExtensionName,
    // needed in order to use negative viewport height
    vk::KHRMaintenance1ExtensionName
};

namespace renderer::vulkan {

#ifdef __SWITCH__
// The performance log's counters (context.cpp).
extern std::atomic<uint64_t> g_vk_acquire_wait_us;
extern std::atomic<uint32_t> g_vk_presents;
extern std::atomic<uint64_t> g_vk_present_us;
extern std::atomic<uint64_t> g_vk_longest_present_us;
#endif

#if defined(__ANDROID__) && defined(USE_ADRENO_TOOLS)
// need to avoid patching bcn per custom driver more than once
static bool patch_bcn_once(void *function_to_patch) {
    static std::unordered_set<void *> patched_functions;

    if (patched_functions.find(function_to_patch) != patched_functions.end()) {
        LOG_INFO("BCeNabler patch already applied");
        return true;
    }

    if (!adrenotools_patch_bcn(function_to_patch))
        return false;

    patched_functions.insert(function_to_patch);
    return true;
}

static bool detect_patch_bcn(bool *support_dxt) {
    // some Adreno GPUs support BCn textures even though they say they don't
    // and we might need to patch a function for it to work

    // create an instance to get the patch address
    vk::ApplicationInfo application_info{
        .apiVersion = VK_API_VERSION_1_0
    };
    vk::InstanceCreateInfo instance_info{
        .pApplicationInfo = &application_info
    };

    vk::UniqueInstance instance = vk::createInstanceUnique(instance_info);
    // we need these 2 functions for the following part of the code
    VULKAN_HPP_DEFAULT_DISPATCHER.vkEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(instance.get(), "vkEnumeratePhysicalDevices"));
    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(instance.get(), "vkGetPhysicalDeviceProperties"));
    VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(instance.get(), "vkDestroyInstance"));

    // assume there is only one gpu
    vk::PhysicalDevice gpu = instance->enumeratePhysicalDevices().front();
    vk::PhysicalDeviceProperties properties = gpu.getProperties();

    const auto type = adrenotools_get_bcn_type(VK_VERSION_MAJOR(properties.driverVersion), VK_VERSION_MINOR(properties.driverVersion), properties.vendorID);
    if (type == ADRENOTOOLS_BCN_PATCH) {
        void *function_to_patch = reinterpret_cast<void *>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(instance.get(), "vkGetPhysicalDeviceFormatProperties"));
        if (patch_bcn_once(function_to_patch)) {
            LOG_INFO("Applied BCeNabler patch");
        } else {
            LOG_INFO("Failed to apply BCeNabler");
            return false;
        }
        *support_dxt = true;
    } else if (type == ADRENOTOOLS_BCN_BLOB) {
        LOG_INFO("BCeNabler skipped, blob BCN support is present");
        *support_dxt = true;
    }

    return true;
}
#endif

#if defined(__linux__) && !defined(__ANDROID__)
static bool has_instance_extension(const std::vector<vk::ExtensionProperties> &available_extensions, const std::string_view target_name) {
    return std::ranges::find_if(available_extensions, [&](const vk::ExtensionProperties &ext) {
        return std::string_view(ext.extensionName.data()) == target_name;
    }) != available_extensions.end();
}

static bool select_linux_surface_extension(VKState &vk_state, const renderer::DisplayHandle &display_handle, std::vector<const char *> &instance_extensions) {
    const auto available_extensions = vk::enumerateInstanceExtensionProperties();

#if defined(HAVE_WAYLAND)
    if (std::holds_alternative<renderer::WaylandDisplayHandle>(display_handle)) {
        if (!has_instance_extension(available_extensions, vk::KHRWaylandSurfaceExtensionName)) {
            LOG_ERROR("Could not find Vulkan instance extension {}", vk::KHRWaylandSurfaceExtensionName);
            return false;
        }
        vk_state.linux_surface_type = LinuxSurfaceType::Wayland;
        instance_extensions.push_back(vk::KHRWaylandSurfaceExtensionName);
        return true;
    }
#endif

#if defined(HAVE_X11)
    if (const auto *x11 = std::get_if<renderer::X11DisplayHandle>(&display_handle)) {
        if (has_instance_extension(available_extensions, vk::KHRXlibSurfaceExtensionName)) {
            vk_state.linux_surface_type = LinuxSurfaceType::Xlib;
            instance_extensions.push_back(vk::KHRXlibSurfaceExtensionName);
            return true;
        }
#if defined(VK_USE_PLATFORM_XCB_KHR)
        if (x11->connection && has_instance_extension(available_extensions, "VK_KHR_xcb_surface")) {
            vk_state.linux_surface_type = LinuxSurfaceType::Xcb;
            instance_extensions.push_back("VK_KHR_xcb_surface");
            LOG_INFO("Falling back to XCB Vulkan surface extension");
            return true;
        }
#endif
        LOG_ERROR("Could not find a supported Vulkan surface extension for X11 (tried xlib then xcb)");
        return false;
    }
#endif

    LOG_ERROR("Unsupported display handle on Linux");
    return false;
}
#endif

static bool device_is_compatible(const vk::PhysicalDevice &device) {
    const std::vector<vk::ExtensionProperties> available_extensions = device.enumerateDeviceExtensionProperties();

    std::set<std::string> required_extensions(required_device_extensions.begin(), required_device_extensions.end());
    for (const auto &extension : available_extensions)
        required_extensions.erase(extension.extensionName);

    return required_extensions.empty();
}

static bool select_queues(VKState &vk_state,
    std::vector<vk::DeviceQueueCreateInfo> &queue_infos, std::vector<std::vector<float>> &queue_priorities) {
    // TODO: Better queue allocation.

    /**
     * Here's the idea:
     *  - Dedicated queues to a task (e.g. with only graphics bit set) are faster.
     *  - Queues that appear first in the list are faster.
     *  - We really just need a queue for Graphics and Transfer right now afaik.
     *  - Multiple queues families can do the same thing.
     *  - Multiple different queues should be chosen if available.
     * The current algorithm only picks the first one it finds, a new algorithm should be made that takes everything into account.
     */

    bool found_graphics = false, found_transfer = false;

    for (uint32_t i = 0; i < vk_state.physical_device_queue_families.size(); i++) {
        const auto &queue_family = vk_state.physical_device_queue_families[i];

        // MoltenVK does not accept nullptr a pPriorities for some reason.
        std::vector<float> &priorities = queue_priorities.emplace_back(queue_family.queueCount, 1.0f);

        // Only one DeviceQueueCreateInfo should be created per family.
        if (!found_graphics && (queue_family.queueFlags & vk::QueueFlagBits::eGraphics)
#ifndef __ANDROID__
            && (queue_family.queueFlags & vk::QueueFlagBits::eTransfer)
#endif
            && vk_state.physical_device.getSurfaceSupportKHR(i, vk_state.screen_renderer.surface)) {
            vk::DeviceQueueCreateInfo queue_create_info{
                .queueFamilyIndex = i,
                .queueCount = queue_family.queueCount,
                .pQueuePriorities = priorities.data()
            };
            queue_infos.emplace_back(std::move(queue_create_info));
            vk_state.general_family_index = i;
            vk_state.transfer_family_index = i;
            found_graphics = true;
            found_transfer = true;
        }
        // for now use the same queue for graphics and transfer, to be improved on later
        /* else if (!found_transfer && queue_family.queueFlags&vk::QueueFlagBits::eTransfer) {
            vk::DeviceQueueCreateInfo queue_create_info{
                .queueFamilyIndex = i,
                .queueCount = queue_family.queueCount,
                .pQueuePriorities = priorities.data()
            };
            queue_infos.emplace_back(std::move(queue_create_info));
            vk_state.transfer_family_index = i;
            found_transfer = true;
        }
        */

        if (found_graphics && found_transfer)
            break;
    }

    return found_graphics && found_transfer;
}

// Adapted from https://github.com/SaschaWillems/vulkan.gpuinfo.org/blob/master/includes/functions.php
static std::string get_driver_version(uint32_t vendor_id, uint32_t version_raw) {
    // NVIDIA
    if (vendor_id == 4318)
        return fmt::format("{}.{}.{}.{}", (version_raw >> 22) & 0x3ff, (version_raw >> 14) & 0x0ff, (version_raw >> 6) & 0x0ff, version_raw & 0x003f);

#ifdef _WIN32
    // Intel drivers on Windows
    if (vendor_id == 0x8086)
        return fmt::format("{}.{}", version_raw >> 14, version_raw & 0x3fff);
#endif

    // Use Vulkan version conventions if vendor mapping is not available
    return fmt::format("{}.{}.{}", (version_raw >> 22) & 0x3ff, (version_raw >> 12) & 0x3ff, version_raw & 0xfff);
}

bool create(std::unique_ptr<renderer::State> &state, const Config &config) {
    auto &vk_state = dynamic_cast<VKState &>(*state);

    return vk_state.create(state, config);
}

VKState::VKState(int gpu_idx)
    : gpu_idx(gpu_idx)
    , surface_cache(*this)
    , pipeline_cache(*this)
    , texture_cache(*this)
    , screen_renderer(*this)
    , buffer_trapping(*this) {
    // the surface cache has its own tracking
    can_protect_memory = false;
    tracks_surfaces = false;
}

void VKState::submit_general(const vk::SubmitInfo &submit_info, vk::Fence fence, const char *stage) {
    const std::lock_guard<std::mutex> lock(general_queue_mutex);
#ifdef __SWITCH__
    buffer_trapping.clean_pending();
#endif
    try {
        general_queue.submit(submit_info, fence);
    } catch (const vk::SystemError &error) {
        LOG_CRITICAL("Vulkan {} failed: {}", stage, error.what());
        throw;
    }
}

void VKState::wait_upload_fence(vk::Fence fence) {
    while (!render_abort.load(std::memory_order_relaxed) && !device_lost.load(std::memory_order_acquire)) {
        vk::Result result;
        try {
            result = device.waitForFences(fence, VK_TRUE, 100'000'000ULL);
        } catch (const vk::SystemError &) {
            device_lost.store(true, std::memory_order_release);
            throw;
        }
        if (result == vk::Result::eSuccess)
            return;
        if (result == vk::Result::eTimeout)
            continue;
        if (result == vk::Result::eErrorDeviceLost)
            device_lost.store(true, std::memory_order_release);
        throw std::runtime_error("Texture staging fence wait failed");
    }
    throw std::runtime_error("Texture staging upload aborted");
}

void VKState::submit_general_sequence(const std::vector<vk::CommandBuffer> &commands, vk::Fence fence) {
    assert(!commands.empty());
    // Keep uploads and rendering separate, with no worker submissions between them.
    const std::lock_guard<std::mutex> lock(general_queue_mutex);
#ifdef __SWITCH__
    buffer_trapping.clean_pending();
#endif
    for (size_t i = 0; i < commands.size(); ++i) {
        vk::SubmitInfo submit_info{};
        submit_info.setCommandBuffers(commands[i]);
        try {
            general_queue.submit(submit_info, i + 1 == commands.size() ? fence : vk::Fence{});
        } catch (const vk::SystemError &error) {
            LOG_CRITICAL("Vulkan scene submission {}/{} failed: {}", i + 1, commands.size(), error.what());
            throw;
        }
    }
}

vk::Result VKState::present_general(const vk::PresentInfoKHR &present_info) {
    const std::lock_guard<std::mutex> lock(general_queue_mutex);
#ifdef __SWITCH__
    return lsfg::present(*this, present_info);
#else
    return general_queue.presentKHR(&present_info);
#endif
}

vk::Result VKState::submit_and_present_general(const vk::SubmitInfo &submit_info,
    vk::Fence fence, const vk::PresentInfoKHR &present_info, const vk::PresentInfoKHR *extra_present) {
    // Present waits on a semaphore signalled by this submission. Keep the pair
    // atomic with respect to worker-thread uploads and surface synchronisation.
    const std::lock_guard<std::mutex> lock(general_queue_mutex);
#ifdef __SWITCH__
    buffer_trapping.clean_pending();
#endif
    try {
        general_queue.submit(submit_info, fence);
    } catch (const vk::SystemError &error) {
        LOG_CRITICAL("Vulkan swapchain frame submission failed: {}", error.what());
        throw;
    }
    if (extra_present) {
        // (its result is its own: the guest's window going away does not concern the main swapchain)
        const vk::Result extra_result = general_queue.presentKHR(extra_present);
        if (extra_result != vk::Result::eSuccess && extra_result != vk::Result::eSuboptimalKHR)
            LOG_WARN("The extra swapchain's present failed: {}", vk::to_string(extra_result));
    }
#ifdef __SWITCH__
    return lsfg::present(*this, present_info);
#else
    return general_queue.presentKHR(&present_info);
#endif
}

void VKState::wait_device_idle() {
    const std::lock_guard<std::mutex> lock(general_queue_mutex);
    // A lost device has no work left to wait for and answers every call with the
    // same error. Teardown runs through here on the way out of a lost session, so
    // letting it throw turns a device loss the frontend already handled into an
    // abort - the process dies instead of returning to the launcher.
    if (device_lost.load(std::memory_order_acquire))
        return;
    try {
        device.waitIdle();
    } catch (const vk::SystemError &error) {
        LOG_ERROR("Vulkan device wait failed: {}", error.what());
        device_lost.store(true, std::memory_order_release);
    }
}

VKState::OneTimeCommand VKState::create_one_time_command() {
    std::unique_lock<std::mutex> command_pool_lock(one_time_command_pool_mutex);
    vk::CommandBuffer buffer = vkutil::create_single_time_command(device, one_time_command_pool);
    return OneTimeCommand{ buffer, std::move(command_pool_lock) };
}

void VKState::submit_one_time_command(OneTimeCommand command, const char *stage) {
    // command.command_pool_lock stays held until vkutil has submitted, waited,
    // and freed the command buffer from the shared pool.
    const std::lock_guard<std::mutex> queue_lock(general_queue_mutex);
#ifdef __SWITCH__
    buffer_trapping.clean_pending();
#endif
    try {
        vkutil::end_single_time_command(device, general_queue, one_time_command_pool, command.buffer);
    } catch (const vk::SystemError &error) {
        LOG_CRITICAL("Vulkan {} failed: {}", stage, error.what());
        throw;
    }
}

bool VKState::init() {
    shader_version = fmt::format("v{}", shader::CURRENT_VERSION);
    features.use_mask_bit = true;
    return true;
}

bool VKState::create(std::unique_ptr<renderer::State> &state, const Config &config) {
#ifdef __ANDROID__
    const bool custom_driver_requested = !config.current_config.custom_driver_name.empty();
#endif
#ifdef __SWITCH__
    // Host ring copies (per-draw shader info, streamed vertex data) are
    // cleaned with the buffer uploads, before each submission.
    vkutil::deferred_clean = [](void *trapping, const void *address, uint32_t size) {
        static_cast<BufferTrapping *>(trapping)->queue_clean(address, size);
    };
    vkutil::deferred_clean_context = &buffer_trapping;
#endif

    // Create Instance
    {
#if defined(__ANDROID__) && defined(USE_ADRENO_TOOLS)
        PFN_vkGetInstanceProcAddr vk_get_instance_proc_addr = android_driver::resolve_vk_get_instance_proc_addr(config.current_config.custom_driver_name);
        if (!vk_get_instance_proc_addr)
            return false;

        VULKAN_HPP_DEFAULT_DISPATCHER.init(vk_get_instance_proc_addr);

        if (!detect_patch_bcn(&texture_cache.support_dxt))
            return false;
#elif defined(__SWITCH__)
        // The Mesa NVK ICD is statically linked (no shared object to dlopen).
        VULKAN_HPP_DEFAULT_DISPATCHER.init(&::vk_icdGetInstanceProcAddr);
#else
        VULKAN_HPP_DEFAULT_DISPATCHER.init();
#endif

        vk::ApplicationInfo app_info{
            .pApplicationName = app_name, // App Name
            .applicationVersion = VK_MAKE_API_VERSION(0, 0, 0, 1), // App Version
            .pEngineName = org_name, // Engine Name, using org instead.
            .engineVersion = VK_MAKE_API_VERSION(0, 0, 0, 1), // Engine Version
            .apiVersion = VK_API_VERSION_1_0
        };

        std::vector<const char *> instance_extensions;
        instance_extensions.reserve(8);
        auto *frame_host = this->renderer::State::frame;
        if (const auto *provider = frame_host->vulkan_surface_provider()) {
            instance_extensions = provider->instance_extensions();
            if (instance_extensions.empty()) {
                LOG_ERROR("The window gave no Vulkan instance extensions for its surface");
                return false;
            }
        } else {
            instance_extensions.push_back(vk::KHRSurfaceExtensionName);
#ifdef _WIN32
            instance_extensions.push_back(vk::KHRWin32SurfaceExtensionName);
#elif defined(__APPLE__)
            instance_extensions.push_back(vk::EXTMetalSurfaceExtensionName);
#elif defined(__SWITCH__)
            instance_extensions.push_back(vk::NNViSurfaceExtensionName);
#elif !defined(__ANDROID__)
            if (!select_linux_surface_extension(*this, frame_host->handle(), instance_extensions))
                return false;
#endif
        }

        const std::set<std::string> optional_instance_extensions = {
            vk::KHRGetPhysicalDeviceProperties2ExtensionName,
            vk::KHRExternalMemoryCapabilitiesExtensionName,
            vk::KHRDeviceGroupCreationExtensionName,
#ifdef __APPLE__
            vk::KHRPortabilityEnumerationExtensionName,
            vk::EXTLayerSettingsExtensionName,
#endif
        };
        bool has_layer_settings_extension = false;
#ifdef __APPLE__
        bool has_portability_extension = false;
#endif
        for (const vk::ExtensionProperties &prop : vk::enumerateInstanceExtensionProperties()) {
            auto ite = optional_instance_extensions.find(prop.extensionName);
            if (ite != optional_instance_extensions.end()) {
                instance_extensions.push_back(ite->c_str());
#ifdef __APPLE__
                if (*ite == vk::EXTLayerSettingsExtensionName)
                    has_layer_settings_extension = true;
                if (*ite == vk::KHRPortabilityEnumerationExtensionName)
                    has_portability_extension = true;
#endif
            }
        }

#ifdef __APPLE__
        const auto portability_flags = configure_portability_enumeration(instance_extensions, has_portability_extension);
#endif

        // look if we can use the validation layer
        bool has_validation_layer = false;
        const std::array<const std::string, 2> debug_extensions = { VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
            VK_EXT_DEBUG_REPORT_EXTENSION_NAME };
        // use a string, not a string view, on some mali devices the memory gets modified
        std::string found_debug_extension;
        for (const vk::ExtensionProperties &prop : vk::enumerateInstanceExtensionProperties()) {
            const std::string_view extension(prop.extensionName.data());
            for (const auto &debug_ext : debug_extensions) {
                if (debug_ext == extension)
                    found_debug_extension = extension;
            }
        }
        const std::string validation_layer = "VK_LAYER_KHRONOS_validation";
        for (const vk::LayerProperties &layer : vk::enumerateInstanceLayerProperties()) {
            if (std::string_view(layer.layerName.data()) == validation_layer) {
                has_validation_layer = true;
                break;
            }
        }

#ifdef __SWITCH__
        // There is no validation layer on Horizon, but NVK implements
        // VK_EXT_debug_utils itself, so the driver's own diagnostics - shader
        // compiler faults above all - are still reachable. Without this they are
        // dropped and a failed pipeline reaches the log as a bare vk::Result.
        const bool driver_debug_messages = !has_validation_layer
            && found_debug_extension == VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        if (driver_debug_messages)
            instance_extensions.push_back(found_debug_extension.data());
#endif

        std::vector<const char *> instance_layers;
        if (has_validation_layer && !found_debug_extension.empty()) {
            if (config.validation_layer) {
                LOG_INFO("Enabling vulkan validation layers (has a performance impact but allows better error messages)");
                instance_layers.push_back(validation_layer.c_str());
                instance_extensions.push_back(found_debug_extension.data());
            } else {
                LOG_INFO("Disabling Vulkan validation layers (may improve performance but provides limited error messages)");
            }
        }

#ifdef __APPLE__
        const VkBool32 full_image_swizzle = VK_TRUE;
        const VkBool32 resume_lost_device = VK_TRUE;
#ifndef NDEBUG
        const VkBool32 debug = VK_TRUE;
        const int32_t log_level = 4;
#endif
        vk::LayerSettingEXT layer_settings[] = {
            { kMVKMoltenVKDriverLayerName, "MVK_CONFIG_FULL_IMAGE_VIEW_SWIZZLE", vk::LayerSettingTypeEXT::eBool32, 1,
                &full_image_swizzle },
            { kMVKMoltenVKDriverLayerName, "MVK_CONFIG_RESUME_LOST_DEVICE", vk::LayerSettingTypeEXT::eBool32, 1,
                &resume_lost_device },
#ifndef NDEBUG
            { kMVKMoltenVKDriverLayerName, "MVK_CONFIG_DEBUG", vk::LayerSettingTypeEXT::eBool32, 1, &debug },
            { kMVKMoltenVKDriverLayerName, "MVK_CONFIG_LOG_LEVEL", vk::LayerSettingTypeEXT::eInt32, 1, &log_level },
#endif
        };

        vk::LayerSettingsCreateInfoEXT layer_settings_info = {
            .pNext = nullptr,
            .settingCount = static_cast<uint32_t>(std::size(layer_settings)),
            .pSettings = layer_settings,
        };
        const void *instance_create_pnext = has_layer_settings_extension ? &layer_settings_info : nullptr;
#endif

        vk::InstanceCreateInfo instance_info{
#ifdef __APPLE__
            .pNext = instance_create_pnext,
            .flags = portability_flags,
#endif
            .pApplicationInfo = &app_info,
        };
        instance_info.setPEnabledLayerNames(instance_layers);
        instance_info.setPEnabledExtensionNames(instance_extensions);

#ifdef __SWITCH__
        // Enabled for this game (inherits from global when the game has no custom settings)
        lsfg::begin_session(config.current_config.switch_lsfg_enabled,
            config.current_config.switch_lsfg_enabled,
            config.current_config.switch_lsfg_flow_scale,
            config.current_config.switch_lsfg_performance,
            config.current_config.switch_lsfg_120hz);
#endif
        instance = vk::createInstance(instance_info);
        VULKAN_HPP_DEFAULT_DISPATCHER.init(instance);

        bool create_debug_messenger = has_validation_layer && !found_debug_extension.empty() && config.validation_layer;
#ifdef __SWITCH__
        create_debug_messenger |= driver_debug_messages;
#endif
        if (create_debug_messenger) {
            // we support two debugging extensions
            if (found_debug_extension == VK_EXT_DEBUG_UTILS_EXTENSION_NAME) {
                vk::DebugUtilsMessengerCreateInfoEXT debug_info{
                    .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose
#ifdef __SWITCH__
                        // NVK reports its lifetime statistics at Info severity.
                        | vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo
#endif
                        | vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning | vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
                    .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral
                        | vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation | vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance,
                    .pfnUserCallback = debug_util_callback
                };
                debug_messenger = instance.createDebugUtilsMessengerEXT(debug_info);

            } else if (found_debug_extension == VK_EXT_DEBUG_REPORT_EXTENSION_NAME) {
                vk::DebugReportCallbackCreateInfoEXT report_info{
                    .flags = vk::DebugReportFlagBitsEXT::eError,
                    .pfnCallback = debug_report_callback
                };
                debug_report = instance.createDebugReportCallbackEXT(report_info);
            }
        }
    }

    // Create Surface
    if (!screen_renderer.create())
        return false;

    // Select Physical Device
    {
        std::vector<vk::PhysicalDevice> physical_devices = instance.enumeratePhysicalDevices();

        if (gpu_idx > 0 && gpu_idx <= physical_devices.size()) {
            // force choose the gpu
            physical_device = physical_devices[gpu_idx - 1];
        } else {
            // choose a suitable gpu
            for (const auto &device : physical_devices) {
                if (!device_is_compatible(device))
                    continue;

                using enum vk::PhysicalDeviceType;
                const auto device_type = device.getProperties().deviceType;
                if (!physical_device)
                    physical_device = device;
                else if (physical_device.getProperties().deviceType != device_type) {
                    if (device_type == eDiscreteGpu || device_type == eIntegratedGpu)
                        physical_device = device;
                }

                // if it is not a discrete gpu, try to find a discrete one
                if (device_type == eDiscreteGpu)
                    break;
            }
        }

        if (!physical_device) {
            LOG_ERROR("Failed to select Vulkan physical device.");
            return false;
        }

        physical_device_properties = physical_device.getProperties();
        physical_device_features = physical_device.getFeatures();
        physical_device_memory = physical_device.getMemoryProperties();
        physical_device_queue_families = physical_device.getQueueFamilyProperties();

        const auto rgba4_features = physical_device.getFormatProperties(vk::Format::eR4G4B4A4UnormPack16).optimalTilingFeatures;
        const auto required_rgba4_features = vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eSampledImageFilterLinear
            | vk::FormatFeatureFlagBits::eColorAttachment | vk::FormatFeatureFlagBits::eColorAttachmentBlend
            | vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst;
        const auto rgba4_usages = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst
            | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eInputAttachment;
        vk::ImageFormatProperties rgba4_properties;
        const auto rgba4_result = physical_device.getImageFormatProperties(vk::Format::eR4G4B4A4UnormPack16,
            vk::ImageType::e2D, vk::ImageTiling::eOptimal, rgba4_usages, {}, &rgba4_properties);
        if (rgba4_result != vk::Result::eSuccess && rgba4_result != vk::Result::eErrorFormatNotSupported) {
            LOG_ERROR("Failed to query RGBA4444 surface support: {}", vk::to_string(rgba4_result));
            return false;
        }
        support_native_rgba4_surface = rgba4_result == vk::Result::eSuccess
            && (rgba4_features & required_rgba4_features) == required_rgba4_features;
        LOG_INFO("Vulkan RGBA4444 optimal tiling features: {}; surface usage query: {}",
            vk::to_string(rgba4_features), vk::to_string(rgba4_result));

#ifdef __ANDROID__
        if (custom_driver_requested) {
            if (android_driver::is_custom_driver_loaded(
                    config.current_config.custom_driver_name,
                    physical_device_properties.vendorID,
                    physical_device_properties.driverVersion,
                    physical_device_properties.deviceName.data()))
                LOG_INFO("Custom Adreno driver {} injected successfully", config.current_config.custom_driver_name);
            else
                LOG_WARN("Custom Adreno driver {} fell back to the system Vulkan loader", config.current_config.custom_driver_name);
        }
#endif

        LOG_INFO("Vulkan device: {}", physical_device_properties.deviceName.data());
        LOG_INFO("Driver version: {}", get_driver_version(physical_device_properties.vendorID, physical_device_properties.driverVersion));
    }

#ifdef __ANDROID__
    if (physical_device_properties.vendorID == 0x5143) /* vendor ID 0x5143 is Qualcomm, being stock or turnip */ {
        // First I was looking for "Turnip" in the device name, however some turnip driver do not have it in their name for whatever reason....
        // so as a ugly workaround, say it is a turnip driver if the major driver version is less than 100
        uint32_t major_driver_version = physical_device_properties.driverVersion >> 22;
        is_adreno_stock = major_driver_version >= 100;
        is_adreno_turnip = major_driver_version < 100;
    }
#endif

    bool support_dedicated_allocations = false;
    // Create Device
    {
        std::vector<vk::DeviceQueueCreateInfo> queue_infos;
        std::vector<std::vector<float>> queue_priorities;
        if (!select_queues(*this, queue_infos, queue_priorities)) {
            LOG_ERROR("Failed to select proper Vulkan queues. This is likely a bug.");
            return false;
        }

        if (!physical_device.getSurfaceSupportKHR(
                general_family_index, screen_renderer.surface)) {
            LOG_ERROR("Failed to select a Vulkan queue that supports presentation. This is likely a bug.");
            return false;
        }

        features.support_clip_distance = enable_depth_clamp
            && static_cast<bool>(physical_device_features.depthClamp)
            && static_cast<bool>(physical_device_features.shaderClipDistance);
        // A program's own clip planes have nothing to do with the depth clamp, so they need only
        // the device feature.
        features.support_gxm_clip_planes = static_cast<bool>(physical_device_features.shaderClipDistance);

        // use these features (because they are used by the vita GPU) if they are available
        vk::PhysicalDeviceFeatures enabled_features{
            .independentBlend = physical_device_features.independentBlend,
            .depthClamp = features.support_clip_distance ? VK_TRUE : VK_FALSE,
            .fillModeNonSolid = physical_device_features.fillModeNonSolid,
            .wideLines = physical_device_features.wideLines,
            .largePoints = physical_device_features.largePoints,
            .samplerAnisotropy = physical_device_features.samplerAnisotropy,
            .occlusionQueryPrecise = physical_device_features.occlusionQueryPrecise,
            .fragmentStoresAndAtomics = physical_device_features.fragmentStoresAndAtomics,
            .shaderStorageImageExtendedFormats = physical_device_features.shaderStorageImageExtendedFormats,
            .shaderClipDistance = physical_device_features.shaderClipDistance,
            .shaderInt16 = physical_device_features.shaderInt16,
        };

        // look for optional extensions
        std::vector<const char *> device_extensions(required_device_extensions);
        bool temp_bool;
        bool support_global_priority = false;
        bool support_buffer_device_address = false;
        bool support_external_memory = false;
        bool support_shader_interlock = false;
        bool support_vertex_input_dynamic_state = false;
        bool support_legacy_vertex_attributes = false;
#ifdef __SWITCH__
        bool support_timeline_semaphore = false;
#endif
        bool support_image_view_usage = false;
        bool support_depth_clip_enable = false;
        bool support_depth_range_unrestricted = false;
        bool support_depth_clamp_zero_one = false;
        bool support_float_controls = false;
        const std::map<std::string_view, bool *> optional_extensions = {
            { vk::KHRGetMemoryRequirements2ExtensionName, &temp_bool },
            // can be used by vma to improve performance
            { vk::KHRDedicatedAllocationExtensionName, &support_dedicated_allocations },
            // used to tell the driver this application is high priority
            { vk::EXTGlobalPriorityExtensionName, &support_global_priority },
            // can be used to specify which format will be used by mutable images
            { vk::KHRImageFormatListExtensionName, &surface_cache.support_image_format_specifier },
            // allows sRGB views to exclude storage usage inherited from UNORM images
            { vk::KHRMaintenance2ExtensionName, &support_image_view_usage },
            // textures that are mirrored once and then clamped
            { vk::KHRSamplerMirrorClampToEdgeExtensionName, &temp_bool },
            { vk::KHRExternalMemoryExtensionName, &temp_bool },
            { vk::KHRDeviceGroupExtensionName, &temp_bool },
            // can host memory directly be used for gxm memory
            { vk::EXTExternalMemoryHostExtensionName, &support_external_memory },
            // also needed for reading mapped memory in the shader
            { vk::KHRBufferDeviceAddressExtensionName, &support_buffer_device_address },
            // needed for uniform uvec2 arrays not to take twice the size
            { vk::KHRUniformBufferStandardLayoutExtensionName, &support_standard_layout },
#ifdef __SWITCH__
            // LSFG's internal scheduling uses timeline semaphores. On Vulkan
            // 1.0/1.1 drivers this extension must be enabled explicitly.
            { vk::KHRTimelineSemaphoreExtensionName, &support_timeline_semaphore },
#endif
            // makes FSR faster
            { vk::KHRShaderFloat16Int8ExtensionName, &support_float16 },
            // halves that round as a Vita's do, on any GPU
            { vk::KHRShaderFloatControlsExtensionName, &support_float_controls },
            { vk::EXTPipelineCreationCacheControlExtensionName, &support_pipeline_creation_cache_control },
            { vk::EXTPipelineCreationFeedbackExtensionName, &support_pipeline_creation_feedback },
            // used for accurate programmable blending on desktop GPUs
            { vk::EXTFragmentShaderInterlockExtensionName, &support_shader_interlock },
            { VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, &support_vertex_input_dynamic_state },
            { VK_EXT_LEGACY_VERTEX_ATTRIBUTES_EXTENSION_NAME, &support_legacy_vertex_attributes },
            // Preserve unnormalized floating-point depth without clipping or clamping.
            { vk::EXTDepthClipEnableExtensionName, &support_depth_clip_enable },
            { vk::EXTDepthRangeUnrestrictedExtensionName, &support_depth_range_unrestricted },
            { vk::EXTDepthClampZeroOneExtensionName, &support_depth_clamp_zero_one },
            { vk::KHRDepthClampZeroOneExtensionName, &support_depth_clamp_zero_one },
#ifdef __APPLE__
            // Needed to create the MoltenVK device
            { vk::KHRPortabilitySubsetExtensionName, &temp_bool },
#endif
            // used for coherent framebuffer fetch
            { VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME, &support_rasterized_order_access },
#ifdef __ANDROID__
            // dependencies of VK_ANDROID_external_memory_android_hardware_buffer
            { VK_KHR_BIND_MEMORY_2_EXTENSION_NAME, &temp_bool },
            { VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME, &temp_bool },
            { VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, &temp_bool },
            // used for memory trapping in android
            { VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME, &support_android_buffer_import },
            { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, &support_unix_fd_import },
#endif
        };

        for (const vk::ExtensionProperties &ext : physical_device.enumerateDeviceExtensionProperties()) {
            auto it = optional_extensions.find(ext.extensionName.data());
            if (it != optional_extensions.end()) {
                // this extension is available on the GPU
                *it->second = true;
                device_extensions.push_back(it->first.data());
            }
        }

#ifdef __SWITCH__
        support_timeline_semaphore = support_timeline_semaphore
            || physical_device_properties.apiVersion >= VK_API_VERSION_1_2;
        if (lsfg::is_session_prepared()) {
            if (!support_timeline_semaphore) {
                lsfg::disable_session("Timeline semaphores are unavailable on this Vulkan device");
            } else {
                const auto timeline_features = physical_device.getFeatures2<
                    vk::PhysicalDeviceFeatures2,
                    vk::PhysicalDeviceTimelineSemaphoreFeatures>();
                if (!timeline_features.get<vk::PhysicalDeviceTimelineSemaphoreFeatures>().timelineSemaphore)
                    lsfg::disable_session("Timeline semaphores are unavailable on this Vulkan device");
            }
        }
#endif

        support_unclamped_depth = support_depth_clip_enable && support_depth_range_unrestricted && support_depth_clamp_zero_one;
        if (support_unclamped_depth) {
            auto features = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceDepthClipEnableFeaturesEXT, vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT>();
            support_unclamped_depth = features.get<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>().depthClipEnable
                && features.get<vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT>().depthClampZeroOne;
        }
        // Without depthClampZeroOne, depth outside the viewport range is undefined,
        // even with depth clipping disabled and depth_range_unrestricted enabled.
        if (!support_unclamped_depth) {
            std::erase_if(device_extensions, [](const char *name) {
                const std::string_view extension(name);
                return extension == vk::EXTDepthClipEnableExtensionName
                    || extension == vk::EXTDepthRangeUnrestrictedExtensionName
                    || extension == vk::EXTDepthClampZeroOneExtensionName
                    || extension == vk::KHRDepthClampZeroOneExtensionName;
            });
        }

        bool support_memory_mapping = true;
        if (support_buffer_device_address) {
            auto features = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceBufferDeviceAddressFeatures>();
            support_buffer_device_address &= static_cast<bool>(features.get<vk::PhysicalDeviceBufferDeviceAddressFeatures>().bufferDeviceAddress);
        }
        support_memory_mapping &= support_buffer_device_address;

        if (support_standard_layout) {
            auto features = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>();
            support_standard_layout &= static_cast<bool>(features.get<vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>().uniformBufferStandardLayout);
        }
        support_memory_mapping &= support_standard_layout;

#ifdef __APPLE__
        // we need to make a copy of the vertex buffer for moltenvk, so disable memory mapping
        support_memory_mapping = false;
#endif

#ifdef __ANDROID__
        support_android_buffer_import &= SDL_GetAndroidSDKVersion() >= 26;
        support_unix_fd_import &= SDL_GetAndroidSDKVersion() >= 26;
#endif

        // Find which memory mapping methods are supported by the GPU
        supported_mapping_methods_mask = (1 << static_cast<int>(MappingMethod::Disabled));
        if (support_memory_mapping) {
            // No additional check needed for these methods
            mapping_method = MappingMethod::DoubleBuffer;
            supported_mapping_methods_mask |= (1 << static_cast<int>(MappingMethod::DoubleBuffer));
#ifndef __SWITCH__
            // PageTable requires HOST_COHERENT, the one type NVK never
            // cache-maintains on Tegra; External Host covers Switch instead.
            supported_mapping_methods_mask |= (1 << static_cast<int>(MappingMethod::PageTable));
#endif

            if (support_external_memory) {
                // disable this extension on GPUs with an alignment requirement higher than 4096 (should only
                // concern a few intel iGPUs)
                auto props = physical_device.getProperties2KHR<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>();
                support_external_memory = (props.get<vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>().minImportedHostPointerAlignment <= 4096);
            }

            if (support_external_memory)
                supported_mapping_methods_mask |= (1 << static_cast<int>(MappingMethod::ExernalHost));

#ifdef __ANDROID__
            if (support_android_buffer_import || support_unix_fd_import)
                supported_mapping_methods_mask |= (1 << static_cast<int>(MappingMethod::NativeBuffer));
#endif
        }

        if (physical_device_properties.vendorID == 4318) {
            // Nvidia does not allow us to set the device priority higher than normal
            // no need to remove the priority extension
            support_global_priority = false;
        }
        // this is an emulator, tell the system it should have a high priority
        const vk::DeviceQueueGlobalPriorityCreateInfoEXT queue_priority{
            .globalPriority = vk::QueueGlobalPriorityEXT::eHigh
        };
        if (support_global_priority) {
            // add queue_priority to each queue creation info
            for (auto &queue_info : queue_infos) {
                queue_info.pNext = &queue_priority;
            }
        }

        support_float16 &= static_cast<bool>(physical_device_features.shaderInt16);
        if (support_float16) {
            // double check for FP16 support
            auto props = physical_device.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceShaderFloat16Int8Features>();
            support_float16 = static_cast<bool>(props.get<vk::PhysicalDeviceShaderFloat16Int8Features>().shaderFloat16);
        }
        // AMD already rounds halves to nearest without them, and declaring them made a frame 5% slower on a Vega iGPU.
        // On NVIDIA GPUs packHalf2x16 rounds to the nearest even too.
        if (support_float16 && support_float_controls && physical_device_properties.vendorID != 0x1002 && physical_device_properties.vendorID != 0x10DE) {
            auto props = physical_device.getProperties2KHR<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceFloatControlsProperties>();
            const auto &float_controls = props.get<vk::PhysicalDeviceFloatControlsProperties>();
            features.f16_float_controls = float_controls.shaderRoundingModeRTEFloat16 && float_controls.shaderDenormPreserveFloat16;
        }
        // AMD rounds halves to nearest without float controls. Elsewhere, packHalf2x16 may truncate, where a Vita rounds
        // each half to the nearest even.
        features.use_f16_conversion = support_float16 && (features.f16_float_controls || physical_device_properties.vendorID == 0x1002);
        if (features.use_f16_conversion)
            LOG_INFO("Converting halves with OpFConvert{}", features.f16_float_controls ? ", rounding to nearest even with float controls" : "");

        if (support_rasterized_order_access) {
            auto props = physical_device.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT>();
            support_rasterized_order_access = static_cast<bool>(props.get<vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT>().rasterizationOrderColorAttachmentAccess);
            // although both should never be supported at the same time, rasterized order access is far better than shader interlock
            support_shader_interlock = false;
        }

        // An integer attachment preserves F16 NaN payloads lost during float conversion.
        // Its blend state must be independent of the float attachment.
        features.preserve_f16_nan_as_u16 = static_cast<bool>(physical_device_features.independentBlend);

        support_shader_interlock &= static_cast<bool>(physical_device_features.fragmentStoresAndAtomics);
        if (support_shader_interlock && !support_image_view_usage) {
            LOG_WARN("Shader interlock disabled: VK_KHR_maintenance2 is required for separate sRGB attachment and UNORM storage views");
            support_shader_interlock = false;
        }
        if (support_shader_interlock) {
            auto props = physical_device.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT>();
            support_shader_interlock = static_cast<bool>(props.get<vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT>().fragmentShaderSampleInterlock);
            features.support_shader_interlock = support_shader_interlock;
        }

        if (support_pipeline_creation_cache_control) {
            const auto props = physical_device.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDevicePipelineCreationCacheControlFeaturesEXT>();
            support_pipeline_creation_cache_control = static_cast<bool>(props.get<vk::PhysicalDevicePipelineCreationCacheControlFeaturesEXT>().pipelineCreationCacheControl);
        }

        if (support_vertex_input_dynamic_state && support_legacy_vertex_attributes) {
            const auto supported = physical_device.getFeatures2KHR<vk::PhysicalDeviceFeatures2,
                vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT, vk::PhysicalDeviceLegacyVertexAttributesFeaturesEXT>();
            const auto properties = physical_device.getProperties2KHR<vk::PhysicalDeviceProperties2,
                vk::PhysicalDeviceLegacyVertexAttributesPropertiesEXT>();
            support_native_unaligned_vertex_input = supported.get<vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT>().vertexInputDynamicState
                && supported.get<vk::PhysicalDeviceLegacyVertexAttributesFeaturesEXT>().legacyVertexAttributes
                && properties.get<vk::PhysicalDeviceLegacyVertexAttributesPropertiesEXT>().nativeUnalignedPerformance;
        }

        vk::StructureChain<vk::DeviceCreateInfo,
            vk::PhysicalDeviceBufferDeviceAddressFeatures,
            vk::PhysicalDeviceUniformBufferStandardLayoutFeatures,
            vk::PhysicalDeviceShaderFloat16Int8Features,
            vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT,
            vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT,
            vk::PhysicalDevicePipelineCreationCacheControlFeaturesEXT,
            vk::PhysicalDeviceTimelineSemaphoreFeatures,
            vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT,
            vk::PhysicalDeviceLegacyVertexAttributesFeaturesEXT,
            vk::PhysicalDeviceDepthClipEnableFeaturesEXT,
            vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT>
            device_info{
                vk::DeviceCreateInfo{
                    .pEnabledFeatures = &enabled_features },
                vk::PhysicalDeviceBufferDeviceAddressFeatures{
                    .bufferDeviceAddress = VK_TRUE },
                vk::PhysicalDeviceUniformBufferStandardLayoutFeatures{
                    .uniformBufferStandardLayout = VK_TRUE },
                vk::PhysicalDeviceShaderFloat16Int8Features{
                    // FSR uses float16
                    .shaderFloat16 = VK_TRUE },
                vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT{
                    .fragmentShaderSampleInterlock = VK_TRUE },
                vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT{
                    .rasterizationOrderColorAttachmentAccess = VK_TRUE },
                vk::PhysicalDevicePipelineCreationCacheControlFeaturesEXT{
                    .pipelineCreationCacheControl = VK_TRUE },
                vk::PhysicalDeviceTimelineSemaphoreFeatures{
                    .timelineSemaphore = VK_TRUE },
                vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT{
                    .vertexInputDynamicState = VK_TRUE },
                vk::PhysicalDeviceLegacyVertexAttributesFeaturesEXT{
                    .legacyVertexAttributes = VK_TRUE },
                vk::PhysicalDeviceDepthClipEnableFeaturesEXT{
                    .depthClipEnable = VK_TRUE },
                vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT{
                    .depthClampZeroOne = VK_TRUE }
            };
        device_info.get().setQueueCreateInfos(queue_infos);
        device_info.get().setPEnabledExtensionNames(device_extensions);
        if (!support_native_unaligned_vertex_input) {
            device_info.unlink<vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT>();
            device_info.unlink<vk::PhysicalDeviceLegacyVertexAttributesFeaturesEXT>();
        }

        if (!support_unclamped_depth) {
            device_info.unlink<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>();
            device_info.unlink<vk::PhysicalDeviceDepthClampZeroOneFeaturesEXT>();
        }

        if (!support_memory_mapping)
            device_info.unlink<vk::PhysicalDeviceBufferDeviceAddressFeatures>();

        if (!support_standard_layout)
            device_info.unlink<vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>();

        if (!support_rasterized_order_access)
            device_info.unlink<vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT>();

        if (!support_float16)
            device_info.unlink<vk::PhysicalDeviceShaderFloat16Int8Features>();

        if (!support_pipeline_creation_cache_control)
            device_info.unlink<vk::PhysicalDevicePipelineCreationCacheControlFeaturesEXT>();

        if (!support_shader_interlock)
            device_info.unlink<vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT>();

#ifdef __SWITCH__
        if (!lsfg::is_session_prepared())
#endif
            device_info.unlink<vk::PhysicalDeviceTimelineSemaphoreFeatures>();

        try {
            device = physical_device.createDevice(device_info.get());
        } catch (vk::NotPermittedError &) {
            // according to the vk spec, when using a priority higher than medium
            // we can get this error (although I think it will only possibly happen
            // for realtime priority)
            for (auto &queue_info : queue_infos) {
                queue_info.pNext = nullptr;
            }
            device = physical_device.createDevice(device_info.get());
        }
        VULKAN_HPP_DEFAULT_DISPATCHER.init(device);
    }

    // Get Queues
    general_queue = device.getQueue(general_family_index, 0);
    transfer_queue = device.getQueue(transfer_family_index, 0);

    // Create Command Pools
    {
        vk::CommandPoolCreateInfo general_pool_info{
            .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, // Flags
            .queueFamilyIndex = general_family_index // Queue Family Index
        };

        vk::CommandPoolCreateInfo transfer_pool_info{
            .flags = vk::CommandPoolCreateFlagBits::eTransient, // Flags
            .queueFamilyIndex = transfer_family_index // Queue Family Index
        };

        general_command_pool = device.createCommandPool(general_pool_info);
        transfer_command_pool = device.createCommandPool(transfer_pool_info);

        general_pool_info.flags |= vk::CommandPoolCreateFlagBits::eTransient;
        one_time_command_pool = device.createCommandPool(general_pool_info);
        multithread_command_pool = device.createCommandPool(general_pool_info);
    }

    // Allocate Memory for Images and Buffers
    {
        vma::VulkanFunctions vulkan_functions{
            .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
            .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr
        };

        vma::AllocatorCreateInfo allocator_info = {
            // everything vma-related is done on one thread, no need for thread safety
            .flags = vma::AllocatorCreateFlagBits::eExternallySynchronized,
            .physicalDevice = physical_device,
            .device = device,
            .pVulkanFunctions = &vulkan_functions,
            .instance = instance,
            .vulkanApiVersion = VK_API_VERSION_1_0,
        };

        if (support_dedicated_allocations)
            allocator_info.flags |= vma::AllocatorCreateFlagBits::eKhrDedicatedAllocation;

        // if memory mapping is supported
        if (supported_mapping_methods_mask > 1)
            allocator_info.flags |= vma::AllocatorCreateFlagBits::eBufferDeviceAddress;

        allocator = vma::createAllocator(allocator_info);
        vkutil::init(allocator);
    }

    // create the default image and buffer
    {
        default_buffer = vkutil::Buffer(KiB(4));
        default_buffer.init_buffer(vk::BufferUsageFlagBits::eVertexBuffer);

        // create the default image, it must be cleared then transitioned
        default_image = vkutil::Image(1, 1, vk::Format::eR8G8B8A8Unorm);

        default_image.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        auto one_time_command = create_one_time_command();
        const vk::CommandBuffer cmd_buffer = one_time_command.buffer;
        default_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
        // make it white
        vk::ClearColorValue white{
            .float32 = std::array<float, 4>{ 1.0f, 1.0f, 1.0f, 1.0f }
        };
        cmd_buffer.clearColorImage(default_image.image, vk::ImageLayout::eTransferDstOptimal, white, vkutil::color_subresource_range);
        default_image.transition_to(cmd_buffer, vkutil::ImageLayout::StorageImage);

        if (features.preserve_f16_nan_as_u16) {
            default_raw_image = vkutil::Image(1, 1, vk::Format::eR16G16B16A16Uint);
            default_raw_image.init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eInputAttachment | vk::ImageUsageFlagBits::eTransferDst);
            default_raw_image.transition_to(cmd_buffer, vkutil::ImageLayout::StorageImage);
        }

        // the mask of the render targets that don't need one
        default_mask = vkutil::Image(1, 1, vk::Format::eR8G8B8A8Unorm);
        default_mask.init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst);
        default_mask.transition_to(cmd_buffer, vkutil::ImageLayout::StorageImage);
        submit_one_time_command(std::move(one_time_command));

        // create the default sampler
        vk::SamplerCreateInfo sampler_info{
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .addressModeU = vk::SamplerAddressMode::eRepeat,
            .addressModeV = vk::SamplerAddressMode::eRepeat,
            .addressModeW = vk::SamplerAddressMode::eRepeat,
            .minLod = 0.0f,
            .maxLod = 0.0f,
        };
        default_image.sampler = device.createSampler(sampler_info);
    }

    // create the frame objects
    for (int i = 0; i < MAX_FRAMES_RENDERING; i++) {
        FrameObject &frame = frames[i];

        vk::CommandPoolCreateInfo pool_info{
            .queueFamilyIndex = general_family_index
        };

        frame.render_pool = device.createCommandPool(pool_info);
        pool_info.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
        frame.prerender_pool = device.createCommandPool(pool_info);

        frame.destroy_queue.init(device);
    }

    if (!screen_renderer.setup())
        return false;

    init_overlay_font_dirs();

    if (!overlay_renderer.init(*this)) {
        LOG_WARN("Failed to initialize Vulkan overlay renderer, overlays will be disabled");
    }

    support_fsr = screen_renderer.swapchain_supports_fsr;
    support_fsr &= static_cast<bool>(screen_renderer.surface_capabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eStorage);
    // The FSR storage shaders write rgba8; BGRA8 swapchain views are not format-compatible.
    support_fsr &= screen_renderer.surface_format.format == vk::Format::eR8G8B8A8Unorm;
    support_fsr &= static_cast<bool>(physical_device.getFormatProperties(screen_renderer.surface_format.format).optimalTilingFeatures & vk::FormatFeatureFlagBits::eStorageImage);

    return init();
}

void VKState::late_init(const Config &cfg, const std::string_view game_id, MemState &mem) {
    this->mem = &mem;
    shader_debug_dump = cfg.current_config.shader_debug_dump;
    surface_sync_clamp_rt = cfg.surface_sync_clamp_rt;

    bool use_high_accuracy = cfg.current_config.high_accuracy;

    // shader interlock is more accurate but slower
    if (features.support_shader_interlock && use_high_accuracy) {
        LOG_INFO("Using shader interlock for accurate framebuffer fetch emulation");
    } else {
        // We use subpass input to get something similar to direct fragcolor access (there is no difference for the shader)
        features.direct_fragcolor = true;
        features.support_shader_interlock = false;
    }

    LOG_INFO("Vulkan RGBA4444 render surfaces: {}",
        features.support_shader_interlock ? "RGBA8 fallback (typed storage image required by shader interlock)"
                                          : (support_native_rgba4_surface ? "native" : "RGBA8 fallback (native surface usages unsupported)"));

    // texture viewport is faster but not entirely accurate
    if (support_standard_layout && !use_high_accuracy) {
        LOG_INFO("The Vulkan renderer is using texture viewport for better performance");
        features.use_texture_viewport = true;
    }

    // parse the mapping method
    auto &config_mapping = cfg.current_config.memory_mapping;
    MappingMethod request_mapping = MappingMethod::Disabled;
    if (config_mapping == "double-buffer")
        request_mapping = MappingMethod::DoubleBuffer;
    else if (config_mapping == "external-host")
        request_mapping = MappingMethod::ExernalHost;
    else if (config_mapping == "page-table")
        request_mapping = MappingMethod::PageTable;
#ifdef __ANDROID__
    else if (config_mapping == "native-buffer")
        request_mapping = MappingMethod::NativeBuffer;
#endif
    const std::string_view mapping_string[] = { "Disabled", "Double buffer", "External Host", "Page Table", "Native Buffer" };

    if ((1 << static_cast<int>(request_mapping)) & supported_mapping_methods_mask) {
        // we support the requested mapping method
        mapping_method = request_mapping;
    } else {
        LOG_WARN("Requested memory mapping method {} is not supported by {}; using {} instead",
            mapping_string[static_cast<int>(request_mapping)],
            physical_device_properties.deviceName.data(),
            mapping_string[static_cast<int>(mapping_method)]);
    }

    features.enable_memory_mapping = mapping_method != MappingMethod::Disabled;
    features.force_full_precision = cfg.current_config.force_full_precision;
#ifdef __SWITCH__
    // it makes shaders with many halves twice as large
    features.emulate_vita_precision = features.force_full_precision;
    features.keep_unrounded_halves = !features.force_full_precision;
    features.use_register_block = features.enable_memory_mapping;
#else
    features.emulate_vita_precision = use_high_accuracy;
#endif

#ifdef __ANDROID__
    if (mapping_method == MappingMethod::NativeBuffer) {
        // dynamically load the symbols
        void *libandroid = dlopen("libandroid.so", RTLD_LAZY);
        _AHardwareBuffer_getNativeHandle = reinterpret_cast<decltype(_AHardwareBuffer_getNativeHandle)>(dlsym(libandroid, "AHardwareBuffer_getNativeHandle"));
        _AHardwareBuffer_allocate = reinterpret_cast<decltype(_AHardwareBuffer_allocate)>(dlsym(libandroid, "AHardwareBuffer_allocate"));
        _AHardwareBuffer_lock = reinterpret_cast<decltype(_AHardwareBuffer_lock)>(dlsym(libandroid, "AHardwareBuffer_lock"));
        _AHardwareBuffer_unlock = reinterpret_cast<decltype(_AHardwareBuffer_unlock)>(dlsym(libandroid, "AHardwareBuffer_unlock"));
        _AHardwareBuffer_release = reinterpret_cast<decltype(_AHardwareBuffer_release)>(dlsym(libandroid, "AHardwareBuffer_release"));
    }
#endif

#ifdef __SWITCH__
    // Keep the effective settings visible in normal Switch crash logs. The
    // launcher's default warning log level otherwise filters the corresponding
    // renderer and pipeline-cache informational messages.
    LOG_WARN("Switch Vulkan runtime: memory mapping={}, async pipeline compilation={}, surface sync={}",
        mapping_string[static_cast<int>(mapping_method)],
        cfg.current_config.async_pipeline_compilation ? "enabled" : "disabled",
        cfg.current_config.disable_surface_sync ? "disabled" : "enabled");
#else
    LOG_INFO("Using the following memory mapping method: {}", mapping_string[static_cast<int>(mapping_method)]);
#endif
#ifdef __SWITCH__
    // Horizon has no resumable page faults, so guest reads of render targets cannot be
    // trapped: write every linear surface back to guest memory at scene end instead.
    surface_cache.can_mprotect_mapped_memory = false;
#endif

#if defined(__linux__) && !defined(__ANDROID__) // According to my tests (Macdu), mprotect on buffers (mapped with external memory host) only works with Nvidia drivers
    surface_cache.can_mprotect_mapped_memory = mapping_method == MappingMethod::DoubleBuffer
        || std::string_view(physical_device_properties.deviceName).contains("NVIDIA");
#endif

    pipeline_cache.init(support_rasterized_order_access);

#if defined(VITA3K_IDENTITY_MEMORY)
    // Write tracking (mem.cpp) sees every CPU write to a large texture's pages,
    // Vita3K's own copies of rendered surfaces back to guest memory included,
    // so large textures are not re-hashed every scene. Except with External
    // Host: there the GPU shares guest pages, writes them without faulting,
    // and the kernel will not reprotect pages mapped for it.
    texture_cache.init(cfg.switch_texture_protection && mapping_method != MappingMethod::ExernalHost, texture_folder(), game_id);
    surface_cache.set_write_watch_enabled(cfg.switch_texture_protection && mapping_method != MappingMethod::ExernalHost);
    buffer_trapping.page_protection = cfg.switch_buffer_protection;
    buffer_trapping.batched_clean = cfg.switch_batched_clean;
    LOG_INFO("Switch guest memory tracking: textures {}, buffers {}, cache cleaning {}",
        cfg.switch_texture_protection ? "write-protected" : "hashed",
        cfg.switch_buffer_protection ? "write-protected" : "hashed",
        cfg.switch_batched_clean ? "batched" : "per upload");
#elif defined(__SWITCH__)
    // Horizon cannot resume page faults from generated guest code, so retain the
    // established hash-based texture invalidation path on Switch.
    texture_cache.init(false, texture_folder(), game_id);
#else
    texture_cache.init(true, texture_folder(), game_id);
#endif

    // The thread runs before any command, so work queued without a context, like a transfer's sync signal,
    // and a finish both find it
    completions.start_thread(*this, mem);
}

void VKState::cleanup() {
    const auto release_descriptor_sets = [](FrameDescriptor &descriptor) {
        std::vector<vk::DescriptorSet>().swap(descriptor.sets);
        descriptor.descriptors_idx = 0;
    };

    wait_device_idle();
#ifdef __SWITCH__
    {
        const std::lock_guard<std::mutex> lock(general_queue_mutex);
        buffer_trapping.clean_pending();
    }
    vkutil::deferred_clean = nullptr;
    vkutil::deferred_clean_context = nullptr;
#endif

#ifdef __SWITCH__
    // LSFG owns Vulkan objects borrowed from this device. Do not release them
    // until every generated/original presentation has completed.
    lsfg::end_session();
#endif

    completions.stop(*this);
    readback_buffers.clear();
    cpu_read_watch.clear();
    surface_writes.clear();

    context = nullptr;

    for (int i = 0; i < MAX_FRAMES_RENDERING; i++) {
        frames[i].rendered_fences.clear();
        for (auto &descriptor : frames[i].vert_descriptors)
            release_descriptor_sets(descriptor);
        for (auto &descriptor : frames[i].frag_descriptors)
            release_descriptor_sets(descriptor);
        release_descriptor_sets(frames[i].color_descriptor);
    }

    pipeline_cache.cleanup();

    for (int i = 0; i < MAX_FRAMES_RENDERING; i++) {
        frames[i].destroy_queue.destroy_objects();
        for (const vk::QueryPool pool : frames[i].visibility_query_pools)
            device.destroy(pool);
        frames[i].visibility_query_pools.clear();
    }
    for (const vk::QueryPool pool : free_visibility_pools)
        device.destroy(pool);
    free_visibility_pools.clear();

    screen_renderer.cleanup();

    overlay_renderer.destroy();

    surface_cache.cleanup();

    texture_cache.cleanup();

    for (auto &[addr, mapping] : mapped_memories) {
        if (auto *ext = std::get_if<ExternalBuffer>(&mapping.buffer_impl)) {
            device.destroyBuffer(mapping.buffer);
            device.freeMemory(ext->memory);
#ifdef __ANDROID__
            if (mapping_method == MappingMethod::NativeBuffer && ext->extra) {
                AHardwareBuffer *hardware_buffer = reinterpret_cast<AHardwareBuffer *>(ext->extra);
                _AHardwareBuffer_unlock(hardware_buffer, nullptr);
                if (support_android_buffer_import)
                    _AHardwareBuffer_release(hardware_buffer);
            }
#endif
        }
    }
    mapped_memories.clear();
    buffer_trapping.trapped_buffers.clear();
#ifdef __SWITCH__
    buffer_trapping.switch_entries.clear();
#endif

    default_image.destroy();
    default_raw_image.destroy();
    default_mask.destroy();
    default_buffer.destroy();

    for (auto &pool : frame_descriptor_pools)
        device.destroy(pool);
    frame_descriptor_pools.clear();

    for (int i = 0; i < MAX_FRAMES_RENDERING; i++) {
        device.destroy(frames[i].render_pool);
        frames[i].render_pool = nullptr;
        device.destroy(frames[i].prerender_pool);
        frames[i].prerender_pool = nullptr;
    }

    device.destroy(general_command_pool);
    general_command_pool = nullptr;
    device.destroy(one_time_command_pool);
    one_time_command_pool = nullptr;
    device.destroy(transfer_command_pool);
    transfer_command_pool = nullptr;
    device.destroy(multithread_command_pool);
    multithread_command_pool = nullptr;

    allocator.destroy();

    vkutil::deinit();

    device.destroy();

    if (debug_messenger) {
        instance.destroyDebugUtilsMessengerEXT(debug_messenger);
        debug_messenger = nullptr;
    }
    if (debug_report) {
        instance.destroyDebugReportCallbackEXT(debug_report);
        debug_report = nullptr;
    }

    instance.destroy();

    gxp_ptr_map.clear();
    shaders_cache_hashs.clear();
    frame_timestamp = 1;
    current_frame_idx = 1;
    last_scene_id = 0;
    shaders_count_compiled = 0;
    programs_count_pre_compiled = 0;
    should_display = false;
    render_abort = false;
}

void VKState::render_frame(DisplayState &display, const GxmState &gxm, MemState &mem) {
    // we are displaying this frame, wait for a new one
    should_display = false;

    DisplayFrameInfo frame;
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        frame = display.next_rendered_frame;
    }

    update_overlays();
    bool has_overlays = false;
    if (overlay_manager) {
        overlay_manager->lock_shared();
        has_overlays = overlay_manager->has_visible();
        overlay_manager->unlock_shared();
    }

    if (!frame.base && !has_overlays)
        return;

#ifdef __SWITCH__
    const auto acquire_start = std::chrono::steady_clock::now();
    switch_trace(SwitchTrace::AcquireBegin);
    const bool acquired = screen_renderer.acquire_swapchain_image();
    switch_trace(SwitchTrace::AcquireEnd);
    g_vk_acquire_wait_us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - acquire_start)
                                           .count()),
        std::memory_order_relaxed);
    if (!acquired)
        return;
#else
    if (!screen_renderer.acquire_swapchain_image())
        return;
#endif

    // store viewport for touch
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        display.viewport_frame_size = frame.image_size;
        display.viewport_drawable_w = static_cast<int>(screen_renderer.extent.width);
        display.viewport_drawable_h = static_cast<int>(screen_renderer.extent.height);
        const DisplayRect rect = display_rect(display_aspect_ratio(frame.image_size.x, frame.image_size.y), screen_renderer.extent.width, screen_renderer.extent.height);
        display.viewport_x = rect.x;
        display.viewport_y = rect.y;
        display.viewport_w = rect.w;
        display.viewport_h = rect.h;
    }

    if (has_overlays && screen_renderer.current_cmd_buffer) {
        overlay_renderer.prepare(screen_renderer.current_cmd_buffer,
            *overlay_manager,
            display.viewport_w, display.viewport_h,
            screen_renderer.swapchain_image_idx);
    }

    // a frame larger than the device can create as an image can't be shown, it is left black
    const uint32_t max_image_dimension = physical_device_properties.limits.maxImageDimension2D;
    const bool frame_too_large = frame.base && (static_cast<uint32_t>(frame.image_size.x) > max_image_dimension || static_cast<uint32_t>(frame.image_size.y) > max_image_dimension);

    if (frame.base && !frame_too_large) {
        // Check if the surface exists
        Viewport viewport;
        viewport.width = static_cast<uint32_t>(frame.image_size.x * res_multiplier);
        viewport.height = static_cast<uint32_t>(frame.image_size.y * res_multiplier);

        vk::ImageLayout layout = vk::ImageLayout::eGeneral;
        vk::ImageView surface_handle = surface_cache.sourcing_color_surface_for_presentation(
            frame.base, frame.pitch, viewport);
        log_presentation(frame, static_cast<bool>(surface_handle), mem);

        // the frame is uploaded through the staging buffer, a frame that doesn't fit in it is left black
        const bool fits_in_staging = static_cast<uint64_t>(frame.pitch) * static_cast<uint64_t>(frame.image_size.y) * 4 <= ScreenRenderer::STAGING_SIZE;

        if (!surface_handle && fits_in_staging) {
            vkutil::Image &vita_surface = screen_renderer.vita_surface[screen_renderer.swapchain_image_idx];
            if (frame.image_size.x != vita_surface.width || frame.image_size.y != vita_surface.height) {
                // re-create the image
                vita_surface.destroy();
                vita_surface = vkutil::Image(frame.image_size.x, frame.image_size.y, vk::Format::eR8G8B8A8Unorm);
                vita_surface.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
            }

            // copy surface to staging buffer
            const vk::DeviceSize texture_data_size = vk::DeviceSize(frame.pitch) * frame.image_size.y * 4;
            auto &staging = screen_renderer.vita_surface_staging[screen_renderer.swapchain_image_idx];
            if (staging.size < texture_data_size) {
                staging.destroy();
                staging = vkutil::Buffer(texture_data_size);
                staging.init_buffer(vk::BufferUsageFlagBits::eTransferSrc, vkutil::vma_mapped_alloc_cached);
            }
            // The game can have freed the frame since, then it is black
            const uint32_t frame_bytes = (frame.pitch * (frame.image_size.y - 1) + frame.image_size.x) * 4;
            if (!read_guest(mem, staging.mapped_data, frame.base.address(), frame_bytes))
                memset(staging.mapped_data, 0, texture_data_size);
            if (!staging.is_host_coherent())
                staging.flush(0, texture_data_size);
#ifdef __SWITCH__
            else
                armDCacheClean(staging.mapped_data, texture_data_size);
#endif

            // copy staging buffer to image
            auto &cmd_buffer = screen_renderer.current_cmd_buffer;
            vita_surface.transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst);
            vk::BufferImageCopy region{
                .bufferOffset = 0,
                .bufferRowLength = frame.pitch,
                .bufferImageHeight = static_cast<uint32_t>(frame.image_size.y),
                .imageSubresource = vkutil::color_subresource_layer,
                .imageOffset = { 0, 0, 0 },
                .imageExtent = { static_cast<uint32_t>(frame.image_size.x), static_cast<uint32_t>(frame.image_size.y), 1 }
            };
            cmd_buffer.copyBufferToImage(staging.buffer, vita_surface.image, vk::ImageLayout::eTransferDstOptimal, region);

            vita_surface.transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage);

            surface_handle = vita_surface.view;
            viewport = {
                .offset_x = 0,
                .offset_y = 0,
                .width = static_cast<uint32_t>(frame.image_size.x),
                .height = static_cast<uint32_t>(frame.image_size.y),
                .texture_width = static_cast<uint32_t>(frame.image_size.x),
                .texture_height = static_cast<uint32_t>(frame.image_size.y)
            };
            layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        }

        if (surface_handle) {
            screen_renderer.frame_aspect = display_aspect_ratio(frame.image_size.x, frame.image_size.y);
            screen_renderer.render(surface_handle, layout, viewport);
        } else {
            screen_renderer.begin_default_render_pass();
        }
    } else if (has_overlays || frame_too_large) {
        screen_renderer.begin_default_render_pass();
    }

    if (has_overlays && screen_renderer.current_cmd_buffer) {
        overlay_renderer.render(screen_renderer.current_cmd_buffer,
            screen_renderer.default_render_pass,
            screen_renderer.extent,
            display.viewport_x, display.viewport_y,
            display.viewport_w, display.viewport_h);
    }
}

void VKState::log_presentation(const DisplayFrameInfo &frame, bool from_surface, MemState &mem) {
    presented_frames++;
    const std::string what = fmt::format("{}x{} pitch {} format 0x{:X}: {}", frame.image_size.x, frame.image_size.y, frame.pitch,
        frame.pixelformat, from_surface ? "the game's GPU surface" : "the game's memory");
    if (what != presentation_last && presentation_logs < 24) {
        presentation_last = what;
        presentation_logs++;
        LOG_INFO("Display: frame {} at 0x{:X}, {}{}", presented_frames, frame.base.address(), what,
            from_surface ? std::string() : " (" + surface_cache.describe_presentation_miss(frame.base, frame.pitch) + ")");
    }
    if (presented_frames != 600 || frame.image_size.x <= 0 || frame.image_size.y <= 0)
        return;

    // 16 x 16 pixels across the frame: how many are not black, and their average.
    std::vector<uint32_t> pixels;
    uint32_t width = static_cast<uint32_t>(frame.image_size.x), height = static_cast<uint32_t>(frame.image_size.y), stride = frame.pitch;
    if (from_surface) {
        width = static_cast<uint32_t>(frame.image_size.x * res_multiplier);
        height = static_cast<uint32_t>(frame.image_size.y * res_multiplier);
        pixels = surface_cache.dump_frame(frame.base, width, height, frame.pitch);
        stride = width;
    } else {
        pixels.resize(static_cast<size_t>(stride) * height);
        if (!read_guest(mem, pixels.data(), frame.base.address(), static_cast<uint32_t>(pixels.size() * sizeof(uint32_t))))
            pixels.clear();
    }
    if (pixels.size() < static_cast<size_t>(stride) * height) {
        LOG_INFO("Display: 600 frames in, the shown frame could not be read back");
        return;
    }
    int lit = 0;
    uint64_t sum[3] = {};
    for (uint32_t gy = 0; gy < 16; gy++)
        for (uint32_t gx = 0; gx < 16; gx++) {
            const uint32_t p = pixels[static_cast<size_t>((gy * 2 + 1) * height / 32) * stride + (gx * 2 + 1) * width / 32];
            const uint32_t r = p & 0xFF, g = (p >> 8) & 0xFF, b = (p >> 16) & 0xFF;
            lit += (r | g | b) > 8;
            sum[0] += r, sum[1] += g, sum[2] += b;
        }
    LOG_INFO("Display: 600 frames in, {} of 256 sampled pixels of the shown frame are not black (average #{:02X}{:02X}{:02X}), from {}",
        lit, sum[0] / 256, sum[1] / 256, sum[2] / 256, from_surface ? "the GPU surface" : "the game's memory");
}

void VKState::swap_window() {
#ifdef __SWITCH__
    const auto present_start = std::chrono::steady_clock::now();
    switch_trace(SwitchTrace::PresentBegin);
    screen_renderer.swap_window();
    switch_trace(SwitchTrace::PresentEnd);
    const uint64_t present_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - present_start)
            .count());
    g_vk_presents.fetch_add(1, std::memory_order_relaxed);
    g_vk_present_us.fetch_add(present_us, std::memory_order_relaxed);
    uint64_t longest = g_vk_longest_present_us.load(std::memory_order_relaxed);
    while (present_us > longest && !g_vk_longest_present_us.compare_exchange_weak(longest, present_us, std::memory_order_relaxed)) {
    }
#else
    screen_renderer.swap_window();
#endif

    // look once a frame if we need to save the pipeline cache
    const auto time_s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    auto deadline = pipeline_cache.next_pipeline_cache_save.load(std::memory_order_relaxed);
    if (time_s >= deadline && pipeline_cache.next_pipeline_cache_save.compare_exchange_strong(deadline, std::numeric_limits<uint64_t>::max(), std::memory_order_relaxed)) {
        pipeline_cache.save_pipeline_cache_async();
    }
}

std::vector<uint32_t> VKState::dump_frame(DisplayState &display, uint32_t &width, uint32_t &height) {
    DisplayFrameInfo frame;
    {
        std::lock_guard<std::mutex> guard(display.display_info_mutex);
        frame = display.next_rendered_frame;
    }

    width = static_cast<uint32_t>(frame.image_size.x * res_multiplier);
    height = static_cast<uint32_t>(frame.image_size.y * res_multiplier);
    return surface_cache.dump_frame(frame.base, width, height, frame.pitch);
}

uint32_t VKState::get_features_mask() {
    return (uint32_t(features.support_shader_interlock) << 0)
        | (uint32_t(features.use_texture_viewport) << 1)
        | (uint32_t(features.enable_memory_mapping) << 2)
        | (uint32_t(features.support_rgb_attributes) << 3)
        | (uint32_t(pipeline_cache.support_scaled_vertex_attribute) << 4)
        | (uint32_t(features.preserve_f16_nan_as_u16) << 5)
        | (uint32_t(features.use_mask_bit) << 6)
        | (uint32_t(features.direct_fragcolor) << 7)
        | (uint32_t(features.support_texture_barrier) << 8)
        | (uint32_t(features.support_unknown_format) << 9)
        | (uint32_t(features.support_clip_distance) << 10)
        | (uint32_t(features.force_full_precision) << 11)
        | (uint32_t(features.support_gxm_clip_planes) << 12)
        | (uint32_t(support_native_unaligned_vertex_input) << 13)
        | (uint32_t(features.use_f16_conversion) << 14)
        | (uint32_t(features.keep_unrounded_halves) << 15)
        | (uint32_t(features.f16_float_controls) << 16)
        | (uint32_t(features.use_register_block) << 17)
        | (uint32_t(features.emulate_vita_precision) << 18);
}

int VKState::get_supported_filters() {
    int filters = static_cast<int>(Filter::NEAREST) | static_cast<int>(Filter::BILINEAR) | static_cast<int>(Filter::BICUBIC) | static_cast<int>(Filter::FXAA) | static_cast<int>(Filter::SMAA);
    if (support_fsr)
        filters |= static_cast<int>(Filter::FSR);
    return filters;
}

void VKState::set_screen_filter(const std::string_view &filter) {
    std::string name(filter);
    if (filter == "FSR" && !support_fsr) {
        LOG_WARN("Trying to enable FSR but the GPU does not support it");
        name.clear();
    }

    // A command would wait until a paused game goes on
    const std::lock_guard<std::mutex> guard(render_tasks_mutex);
    render_tasks.push_back([this, name = std::move(name)] { screen_renderer.set_filter(name); });
    render_tasks_pending = true;
}

#ifdef __SWITCH__
// A mapping spanning several pool runs (not one contiguous host range) must not be imported.
static bool switch_range_alias_is_flat(const MemState &mem, Address addr, uint32_t size) {
    const uint8_t *const base = Ptr<uint8_t>(addr).get(mem);
    if (!base)
        return false;
    // 64-bit so a mapping ending at the 4 GiB boundary does not wrap.
    const uint64_t end = static_cast<uint64_t>(addr) + size;
    for (uint64_t page = align(static_cast<uint64_t>(addr) + 1, KiB(4)); page < end; page += KiB(4)) {
        if (Ptr<uint8_t>(static_cast<Address>(page)).get(mem) != base + (page - addr))
            return false;
    }
    return true;
}
#endif

bool VKState::map_memory(MemState &mem, Ptr<void> address, uint32_t size) {
    assert(features.enable_memory_mapping);
    // the address should be 4K aligned
    assert((address.address() & 4095) == 0);
    constexpr vk::BufferUsageFlags mapped_memory_flags = vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc;

    auto find_mem_type_with_flag = [&](const vk::MemoryPropertyFlags flags, uint32_t hardware_types) {
        while (hardware_types != 0) {
            // try to find a cached memory type
            int mapped_memory_type = std::countr_zero(hardware_types);
            hardware_types -= (1 << mapped_memory_type);

            if ((physical_device_memory.memoryTypes[mapped_memory_type].propertyFlags & flags) == flags)
                return mapped_memory_type;
        }
        return -1;
    };

    auto find_suitable_mapped_type = [&](uint32_t hardware_types) {
        // first try to find a memory that is both coherent and cached
        int mapped_memory_type = find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCoherent | vk::MemoryPropertyFlagBits::eHostCached, hardware_types);
        if (mapped_memory_type == -1)
            // then only coherent (lower performance)
            mapped_memory_type = find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCoherent, hardware_types);

        if (mapped_memory_type == -1) {
            static bool has_happened = false;
            LOG_CRITICAL_IF(!has_happened, "No coherent memory available for memory mapping!");
            has_happened = true;
            mapped_memory_type = std::countr_zero(hardware_types);
        }

        return static_cast<uint32_t>(mapped_memory_type);
    };

    const auto add_mapping = [&](MappedMemory &&mapping) -> MappedMemory & {
        const std::lock_guard<std::mutex> lock(mapped_memories_mutex);
        return mapped_memories.insert_or_assign(address.address(), std::move(mapping)).first->second;
    };

    switch (mapping_method) {
    case MappingMethod::NativeBuffer: {
#ifdef __ANDROID__
        // if we get there, this means we support the hardware buffer extension
        AHardwareBuffer_Desc buffer_desc{
            .width = static_cast<uint32_t>(size + KiB(4)),
            .height = 1,
            .layers = 1,
            .format = AHARDWAREBUFFER_FORMAT_BLOB,
            .usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER | AHARDWAREBUFFER_USAGE_CPU_READ_MASK | AHARDWAREBUFFER_USAGE_CPU_WRITE_MASK,
        };
        AHardwareBuffer *buffer;
        int err = _AHardwareBuffer_allocate(&buffer_desc, &buffer);
        if (err != 0) {
            LOG_ERROR("Failed to allocate Android hardware buffer, error {}", err);
            return false;
        }
        void *mapped_location;
        err = _AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_MASK | AHARDWAREBUFFER_USAGE_CPU_WRITE_MASK, -1, nullptr, &mapped_location);
        if (err != 0) {
            LOG_ERROR("Failed to lock Android hardware buffer, error {}", err);
            return false;
        }

        vk::DeviceMemory device_memory;
        // prefer this extension
        if (support_android_buffer_import) {
            const vk::AndroidHardwareBufferPropertiesANDROID hardware_props = device.getAndroidHardwareBufferPropertiesANDROID(*buffer);

            uint32_t mapped_memory_type = find_suitable_mapped_type(hardware_props.memoryTypeBits);
            vk::StructureChain<vk::MemoryAllocateInfo, vk::ImportAndroidHardwareBufferInfoANDROID, vk::MemoryAllocateFlagsInfo> alloc_info{
                vk::MemoryAllocateInfo{
                    .allocationSize = size + KiB(4),
                    .memoryTypeIndex = mapped_memory_type },
                vk::ImportAndroidHardwareBufferInfoANDROID{
                    .buffer = buffer },
                vk::MemoryAllocateFlagsInfo{
                    .flags = vk::MemoryAllocateFlagBits::eDeviceAddress }
            };
            device_memory = device.allocateMemory(alloc_info.get());
        } else {
            const native_handle_t *handle = _AHardwareBuffer_getNativeHandle(buffer);
            if (handle == nullptr || handle->numFds == 0 || handle->data[0] == -1) {
                LOG_ERROR("Failed to get native handle");
                return false;
            }

            int fd = handle->data[0];
            const vk::MemoryFdPropertiesKHR fd_props = device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eOpaqueFd, fd);
            uint32_t mapped_memory_type = find_suitable_mapped_type(fd_props.memoryTypeBits);
            vk::StructureChain<vk::MemoryAllocateInfo, vk::ImportMemoryFdInfoKHR, vk::MemoryAllocateFlagsInfo> alloc_info{
                vk::MemoryAllocateInfo{
                    .allocationSize = size + KiB(4),
                    .memoryTypeIndex = mapped_memory_type },
                vk::ImportMemoryFdInfoKHR{
                    .handleType = vk::ExternalMemoryHandleTypeFlagBits::eOpaqueFd,
                    .fd = fd },
                vk::MemoryAllocateFlagsInfo{
                    .flags = vk::MemoryAllocateFlagBits::eDeviceAddress }
            };
            device_memory = device.allocateMemory(alloc_info.get());
        }

        vk::StructureChain<vk::BufferCreateInfo, vk::ExternalMemoryBufferCreateInfoKHR> buffer_info{
            vk::BufferCreateInfo{
                .size = size + KiB(4),
                .usage = mapped_memory_flags,
                .sharingMode = vk::SharingMode::eExclusive },
            vk::ExternalMemoryBufferCreateInfoKHR{
                .handleTypes = support_android_buffer_import ? vk::ExternalMemoryHandleTypeFlagBits::eAndroidHardwareBufferANDROID : vk::ExternalMemoryHandleTypeFlagBits::eOpaqueFd }
        };
        const vk::Buffer mapped_buffer = device.createBuffer(buffer_info.get());
        device.bindBufferMemory(mapped_buffer, device_memory, 0);

        vk::BufferDeviceAddressInfoKHR address_info{
            .buffer = mapped_buffer
        };
        const vk::DeviceAddress buffer_address = device.getBufferAddress(address_info);

        add_external_mapping(mem, address.address(), size, reinterpret_cast<uint8_t *>(mapped_location));
        add_mapping({ address.address(), ExternalBuffer{ device_memory, buffer }, mapped_buffer, size, buffer_address });
#else
        LOG_CRITICAL("Native buffer is only supported on Android!\n");
#endif
        break;
    }
    case MappingMethod::PageTable: {
        // add 4 KiB because we can as an easy way to prevent crashes due to memory accesses right after the memory boundary
        // also make sure later the mapped address is 4K aligned
        vkutil::Buffer buffer(size + KiB(4));
        // this is the guest memory itself, which the guest and the renderer also read: a sequential write access
        // can give write-combined memory, slow to read and where the writes of another thread can show up late
        constexpr vma::AllocationCreateInfo memory_mapped_alloc = {
            .flags = vma::AllocationCreateFlagBits::eMapped | vma::AllocationCreateFlagBits::eHostAccessRandom,
            .usage = vma::MemoryUsage::eAutoPreferHost,
            .requiredFlags = vk::MemoryPropertyFlagBits::eHostCoherent,
            .preferredFlags = vk::MemoryPropertyFlagBits::eHostCached,
        };
        // ask for a 4 KiB aligned buffer so the host memory already is, the offset below is then 0 and
        // the buffer offsets (surface copies for example) keep the alignment of the guest address
        buffer.init_buffer(mapped_memory_flags, memory_mapped_alloc, KiB(4));
        const uintptr_t buffer_ptr_val = std::bit_cast<uintptr_t>(buffer.mapped_data);
        const uintptr_t buffer_offset = align(buffer_ptr_val, KiB(4)) - buffer_ptr_val;
        auto *const mapped_start = std::bit_cast<uint8_t *>(buffer_ptr_val + buffer_offset);

        vk::BufferDeviceAddressInfoKHR address_info{
            .buffer = buffer.buffer
        };
        const vk::DeviceAddress buffer_address = device.getBufferAddress(address_info) + buffer_offset;
        const vk::Buffer mapped_buffer = buffer.buffer;

        add_external_mapping(mem, address.address(), size, mapped_start);
        add_mapping({ address.address(), std::move(buffer), mapped_buffer, size, buffer_address, static_cast<uint32_t>(buffer_offset) });
        break;
    }

    case MappingMethod::ExernalHost: {
        void *host_address = address.get(mem);
#ifdef __SWITCH__
        // The import pins these exact pages; anything not flat committed
        // guest memory gets the Double Buffer treatment instead.
        if (switch_external_mapping_broken
            || !is_valid_addr_range_size(mem, address.address(), size)
            || !switch_range_alias_is_flat(mem, address.address(), size)) {
            LOG_WARN("Mapping at {} ({} KiB) is not flat committed guest memory; double-buffering it",
                log_hex(address.address()), size / 1024);
            goto switch_double_buffer_fallback;
        }
        vk::DeviceMemory switch_import_memory{};
        vk::Buffer switch_import_buffer{};
        try {
#endif
            auto host_mem_props = device.getMemoryHostPointerPropertiesEXT(vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT, host_address);
            assert(host_mem_props.memoryTypeBits != 0);

            int mapped_memory_type = -1;
            auto find_mem_type_with_flag = [&](const vk::MemoryPropertyFlags flags) {
                uint32_t host_mem_types = host_mem_props.memoryTypeBits;
                while (host_mem_types != 0) {
                    // try to find a cached memory type
                    mapped_memory_type = std::countr_zero(host_mem_types);
                    host_mem_types -= (1 << mapped_memory_type);

                    if ((physical_device_memory.memoryTypes[mapped_memory_type].propertyFlags & flags) == flags)
                        return;
                }

                mapped_memory_type = -1;
            };

            // first try to find a memory that is both coherent and cached
            find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCoherent | vk::MemoryPropertyFlagBits::eHostCached);
            if (mapped_memory_type == -1)
                // then only coherent (lower performance)
                find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCoherent);
#ifdef __SWITCH__
            // NVK reports imported host memory as cached/non-coherent.
            if (mapped_memory_type == -1)
                find_mem_type_with_flag(vk::MemoryPropertyFlagBits::eHostCached);
#endif

            if (mapped_memory_type == -1) {
                LOG_CRITICAL_ONCE("No coherent memory available for memory mapping, this may be caused by an old driver!");
                mapped_memory_type = std::countr_zero(host_mem_props.memoryTypeBits);
            }

            vk::StructureChain<vk::MemoryAllocateInfo, vk::ImportMemoryHostPointerInfoEXT, vk::MemoryAllocateFlagsInfo> alloc_info{
                vk::MemoryAllocateInfo{
                    .allocationSize = size,
                    .memoryTypeIndex = static_cast<uint32_t>(mapped_memory_type) },
                vk::ImportMemoryHostPointerInfoEXT{
                    .handleType = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
                    .pHostPointer = host_address },
                vk::MemoryAllocateFlagsInfo{
                    .flags = vk::MemoryAllocateFlagBits::eDeviceAddress }
            };
            const vk::DeviceMemory device_memory = device.allocateMemory(alloc_info.get());
#ifdef __SWITCH__
            switch_import_memory = device_memory;
#endif

            vk::StructureChain<vk::BufferCreateInfo, vk::ExternalMemoryBufferCreateInfoKHR> buffer_info{
                vk::BufferCreateInfo{
                    .size = size,
                    .usage = mapped_memory_flags,
                    .sharingMode = vk::SharingMode::eExclusive },
                vk::ExternalMemoryBufferCreateInfoKHR{
                    .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT }
            };
            const vk::Buffer mapped_buffer = device.createBuffer(buffer_info.get());
#ifdef __SWITCH__
            switch_import_buffer = mapped_buffer;
#endif
            device.bindBufferMemory(mapped_buffer, device_memory, 0);

            vk::BufferDeviceAddressInfoKHR address_info{
                .buffer = mapped_buffer
            };
            const vk::DeviceAddress buffer_address = device.getBufferAddress(address_info);

            add_mapping({ address.address(), ExternalBuffer{ device_memory, host_address }, mapped_buffer, size, buffer_address });
#ifdef __SWITCH__
            static std::atomic_flag logged_import;
            if (!logged_import.test_and_set()) {
                LOG_INFO("External Host import active: guest={} size={} KiB memory_type={}; explicit CPU cache maintenance enabled",
                    log_hex(address.address()), size / 1024, mapped_memory_type);
                if (auto logger = spdlog::default_logger())
                    logger->flush();
            }
        } catch (const vk::SystemError &err) {
            if (switch_import_buffer)
                device.destroyBuffer(switch_import_buffer);
            if (switch_import_memory)
                device.freeMemory(switch_import_memory);
            // One refusal is proof enough; stop attempting imports.
            switch_external_mapping_broken = true;
            LOG_WARN("Host import of the mapping at {} failed ({}); double-buffering guest mappings from now on",
                log_hex(address.address()), err.what());
            goto switch_double_buffer_fallback;
        }
#endif
        break;
    }

#ifdef __SWITCH__
    switch_double_buffer_fallback:
#endif
    case MappingMethod::DoubleBuffer: {
        vkutil::Buffer buffer(size + KiB(4));
#ifdef __SWITCH__
        // NVK's two Tegra memory types are cached/non-coherent and
        // coherent-but-never-maintained. Double Buffer has explicit upload and
        // readback points, so use the cached type and synchronize those points
        // with vkFlush/InvalidateMappedMemoryRanges.
        constexpr vma::AllocationCreateInfo double_buffer_alloc = {
            .flags = vma::AllocationCreateFlagBits::eMapped | vma::AllocationCreateFlagBits::eHostAccessSequentialWrite,
            .usage = vma::MemoryUsage::eAutoPreferHost,
            .requiredFlags = vk::MemoryPropertyFlagBits::eHostVisible,
            .preferredFlags = vk::MemoryPropertyFlagBits::eHostCached,
        };
#else
        constexpr vma::AllocationCreateInfo double_buffer_alloc = {
            .flags = vma::AllocationCreateFlagBits::eMapped | vma::AllocationCreateFlagBits::eHostAccessSequentialWrite,
            .usage = vma::MemoryUsage::eAutoPreferHost,
            .requiredFlags = vk::MemoryPropertyFlagBits::eHostCoherent,
            .preferredFlags = vk::MemoryPropertyFlagBits::eHostCached,
        };
#endif
        buffer.init_buffer(mapped_memory_flags, double_buffer_alloc);

#ifdef __SWITCH__
        vkutil::track_allocation(buffer.allocation, vkutil::MemoryKind::GuestCopy);
        LOG_WARN_ONCE("Switch Double Buffer selected {} host memory; explicit cache synchronization is active",
            buffer.is_host_coherent() ? "coherent/unmaintained" : "cached/non-coherent");
#endif

        vk::BufferDeviceAddressInfoKHR address_info{
            .buffer = buffer.buffer
        };
        const vk::DeviceAddress buffer_address = device.getBufferAddress(address_info);
        const vk::Buffer mapped_buffer = buffer.buffer;
        [[maybe_unused]] MappedMemory &mapping = add_mapping({ address.address(), std::move(buffer), mapped_buffer, size, buffer_address });
#ifdef __SWITCH__
        const size_t hash_block_count = (size + SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE - 1) / SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE;
        mapping.cpu_block_hashes.resize(hash_block_count);
        mapping.cpu_block_hash_valid.resize((hash_block_count + 63) / 64);
        mapping.cpu_block_generation.resize(hash_block_count);
        mapping.cpu_block_change.resize(hash_block_count);
#endif
        break;
    }

    default:
        LOG_CRITICAL("Mapping method not handled, report it to the devs!");
        break;
    }

    return true;
}

void VKState::unmap_memory(MemState &mem, Ptr<void> address) {
    assert(features.enable_memory_mapping);

    auto ite = mapped_memories.find(address.address());
    if (ite == mapped_memories.end()) {
        LOG_CRITICAL("Could not find mapped memory to erase");
        return;
    }

    // we need to wait in case the buffer is being used
    wait_device_idle();

    switch (mapping_method) {
    case MappingMethod::ExernalHost:
        if (auto *ext = std::get_if<ExternalBuffer>(&ite->second.buffer_impl)) {
            device.destroyBuffer(ite->second.buffer);
            device.freeMemory(ext->memory);
        }
#ifdef __SWITCH__
        else
            // A fallback mapping only has trapping state to clear here.
            buffer_trapping.remove_range(address.address(), address.address() + ite->second.size);
#endif
        break;

    case MappingMethod::DoubleBuffer:
#ifndef __SWITCH__
        // Desktop Double Buffer may have active mprotect ranges. Horizon uses
        // checksums instead and never registered an external page-table mapping;
        // calling remove_external_mapping there would assert on a missing entry.
        remove_external_mapping(mem, address.cast<uint8_t>().get(mem), ite->second.size);
#endif
        // remove all the trapping related to these locations
        buffer_trapping.remove_range(address.address(), address.address() + ite->second.size);
        break;

#ifdef __ANDROID__
    case MappingMethod::NativeBuffer: {
        remove_external_mapping(mem, address.cast<uint8_t>().get(mem), ite->second.size);
        device.destroyBuffer(ite->second.buffer);
        ExternalBuffer &buffer = std::get<ExternalBuffer>(ite->second.buffer_impl);
        device.freeMemory(buffer.memory);

        AHardwareBuffer *hardware_buffer = reinterpret_cast<AHardwareBuffer *>(buffer.extra);
        _AHardwareBuffer_unlock(hardware_buffer, nullptr);
        // When using external fd, it takes ownership of the handle, so don't release it in this case
        if (support_android_buffer_import)
            _AHardwareBuffer_release(hardware_buffer);
        break;
    }
#endif

    case MappingMethod::PageTable:
        remove_external_mapping(mem, address.cast<uint8_t>().get(mem), ite->second.size);
        break;

    default:
        LOG_CRITICAL("Mapping method not handled, report it to the devs!");
        break;
    }

    const std::lock_guard<std::mutex> lock(mapped_memories_mutex);
    mapped_memories.erase(ite);
}

std::tuple<vk::Buffer, uint32_t> VKState::get_matching_mapping(const Ptr<void> address) {
    // A game can map a range inside one it already mapped. The nearest base below an address can
    // be such an inner range and need not reach the address, so walk down to the one enclosing it.
    for (auto mapped_memory = mapped_memories.lower_bound(address.address());
        mapped_memory != mapped_memories.end(); ++mapped_memory) {
        if (mapped_memory->first + mapped_memory->second.size > address.address())
            return std::make_tuple(mapped_memory->second.buffer,
                mapped_memory->second.buffer_offset + address.address() - mapped_memory->first);
    }

    // logging an error flushes the log file, which is far too slow to do once per draw
    LOG_ERROR_ONCE("Could not find matching mapped buffer for guest address {:#x}", address.address());
    return { nullptr, 0 };
}

std::tuple<vk::DeviceAddress, int32_t, int32_t> VKState::get_matching_device_address(const Address address) {
    // an inner mapping must not hide the one that encloses the address, as above
    auto mapped_memory = mapped_memories.lower_bound(address);
    while (mapped_memory != mapped_memories.end()
        && static_cast<uint64_t>(mapped_memory->first) + mapped_memory->second.size <= address)
        ++mapped_memory;
    if (mapped_memory == mapped_memories.end()) {
        LOG_ERROR_ONCE("Could not find matching mapped buffer for guest address {:#x}", address);
        return { 0, 0, 0 };
    }

    const int64_t offset = address - mapped_memory->first;
    const int64_t lower_bound = -offset;
    const int64_t upper_bound = static_cast<int64_t>(mapped_memory->second.size) - offset;
    constexpr int64_t min_bound = std::numeric_limits<int32_t>::min();
    constexpr int64_t max_bound = std::numeric_limits<int32_t>::max();

    return {
        mapped_memory->second.buffer_address + offset,
        static_cast<int32_t>(std::clamp(lower_bound, min_bound, max_bound)),
        static_cast<int32_t>(std::clamp(upper_bound, min_bound, max_bound))
    };
}

int VKState::get_max_anisotropic_filtering() {
    return static_cast<int>(physical_device_properties.limits.maxSamplerAnisotropy);
}

void VKState::set_anisotropic_filtering(int anisotropic_filtering) {
    texture_cache.anisotropic_filtering = anisotropic_filtering;
}

int VKState::get_max_2d_texture_width() {
    return static_cast<int>(physical_device_properties.limits.maxImageDimension2D);
}

void VKState::set_async_compilation(bool enable) {
    pipeline_cache.set_async_compilation(enable);
}

uint32_t VKState::get_gpu_version() {
    return physical_device_properties.driverVersion;
}

std::string_view VKState::get_gpu_name() {
    return physical_device_properties.deviceName.data();
}

} // namespace renderer::vulkan

static int get_supported_mapping_methods_mask(const vk::PhysicalDevice &gpu, const bool has_properties2, const vk::detail::DispatchLoaderDynamic &dispatch) {
    int mask = (1 << static_cast<int>(MappingMethod::Disabled));

#ifndef __APPLE__
    if (has_properties2) {
        bool support_buffer_device_address = false;
        bool support_standard_layout = false;
        bool support_external_memory = false;
#ifdef __ANDROID__
        bool support_android_buffer_import = false;
        bool support_unix_fd_import = false;
#endif
        for (const vk::ExtensionProperties &ext : gpu.enumerateDeviceExtensionProperties(nullptr, dispatch)) {
            const std::string_view name(ext.extensionName.data());
            if (name == vk::KHRBufferDeviceAddressExtensionName)
                support_buffer_device_address = true;
            else if (name == vk::KHRUniformBufferStandardLayoutExtensionName)
                support_standard_layout = true;
            else if (name == vk::EXTExternalMemoryHostExtensionName)
                support_external_memory = true;
#ifdef __ANDROID__
            else if (name == VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)
                support_android_buffer_import = true;
            else if (name == VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)
                support_unix_fd_import = true;
#endif
        }

        bool support_memory_mapping = true;
        if (support_buffer_device_address) {
            auto features = gpu.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceBufferDeviceAddressFeatures>(dispatch);
            support_buffer_device_address = static_cast<bool>(features.get<vk::PhysicalDeviceBufferDeviceAddressFeatures>().bufferDeviceAddress);
        }
        support_memory_mapping &= support_buffer_device_address;

        if (support_standard_layout) {
            auto features = gpu.getFeatures2KHR<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>(dispatch);
            support_standard_layout = static_cast<bool>(features.get<vk::PhysicalDeviceUniformBufferStandardLayoutFeatures>().uniformBufferStandardLayout);
        }
        support_memory_mapping &= support_standard_layout;

#ifdef __ANDROID__
        support_android_buffer_import &= SDL_GetAndroidSDKVersion() >= 26;
        support_unix_fd_import &= SDL_GetAndroidSDKVersion() >= 26;
#endif

        if (support_memory_mapping) {
            mask |= (1 << static_cast<int>(MappingMethod::DoubleBuffer));
#ifndef __SWITCH__
            // See VKState::create: no cached+coherent memory type exists on NVK/Tegra.
            mask |= (1 << static_cast<int>(MappingMethod::PageTable));
#endif

            if (support_external_memory) {
                auto props = gpu.getProperties2KHR<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>(dispatch);
                support_external_memory = (props.get<vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>().minImportedHostPointerAlignment <= 4096);
            }

            if (support_external_memory)
                mask |= (1 << static_cast<int>(MappingMethod::ExernalHost));

#ifdef __ANDROID__
            if (support_android_buffer_import || support_unix_fd_import)
                mask |= (1 << static_cast<int>(MappingMethod::NativeBuffer));
#endif
        }
    }
#endif // !__APPLE__

    return mask;
}

renderer::VulkanDeviceInfo renderer::enumerate_vulkan_devices(const std::string &custom_driver_name) {
    VulkanDeviceInfo info;
    info.gpu_names.emplace_back("Automatic");
    info.custom_driver_requested = !custom_driver_name.empty();

    try {
        vk::detail::DispatchLoaderDynamic dispatch;
#ifdef __ANDROID__
        PFN_vkGetInstanceProcAddr vk_get_instance_proc_addr = android_driver::resolve_vk_get_instance_proc_addr(custom_driver_name);
        if (!vk_get_instance_proc_addr)
            return info;

        dispatch.init(vk_get_instance_proc_addr);
#elif defined(__SWITCH__)
        dispatch.init(&::vk_icdGetInstanceProcAddr);
#else
        dispatch.init();
#endif

        vk::ApplicationInfo app_info{
            .apiVersion = VK_API_VERSION_1_0
        };

        std::vector<const char *> instance_extensions;
        bool has_properties2 = false;
#ifdef __APPLE__
        bool has_portability_extension = false;
#endif
        for (const vk::ExtensionProperties &prop : vk::enumerateInstanceExtensionProperties(nullptr, dispatch)) {
            const std::string_view name(prop.extensionName.data());
            if (name == vk::KHRGetPhysicalDeviceProperties2ExtensionName) {
                instance_extensions.push_back(vk::KHRGetPhysicalDeviceProperties2ExtensionName);
                has_properties2 = true;
            }
#ifdef __APPLE__
            else if (name == vk::KHRPortabilityEnumerationExtensionName) {
                has_portability_extension = true;
            }
#endif
        }

#ifdef __APPLE__
        const auto portability_flags = configure_portability_enumeration(instance_extensions, has_portability_extension);
#endif
        vk::InstanceCreateInfo instance_info{
#ifdef __APPLE__
            .flags = portability_flags,
#endif
            .pApplicationInfo = &app_info,
        };
        instance_info.setPEnabledExtensionNames(instance_extensions);

        vk::UniqueInstance instance = vk::createInstanceUnique(instance_info, nullptr, dispatch);
        dispatch.init(instance.get(), dispatch.vkGetInstanceProcAddr);
        std::vector<vk::PhysicalDevice> physical_devices = instance->enumeratePhysicalDevices(dispatch);

        for (const vk::PhysicalDevice &gpu : physical_devices) {
            const vk::PhysicalDeviceProperties properties = gpu.getProperties(dispatch);
            info.gpu_names.emplace_back(properties.deviceName.data());
            info.mapping_method_masks.push_back(get_supported_mapping_methods_mask(gpu, has_properties2, dispatch));
        }

#ifdef __ANDROID__
        if (info.custom_driver_requested && !physical_devices.empty())
            info.custom_driver_loaded = android_driver::is_custom_driver_loaded(
                custom_driver_name,
                physical_devices.front().getProperties(dispatch).vendorID,
                physical_devices.front().getProperties(dispatch).driverVersion,
                physical_devices.front().getProperties(dispatch).deviceName.data());
#endif
    } catch (const std::exception &e) {
        LOG_WARN("Vulkan device enumeration failed: {}", e.what());
    }

    return info;
}

namespace renderer::vulkan {

void VKState::precompile_shader(const ShadersHash &hash, const Config &) {
    Sha256Hash empty_hash{};
    if (hash.vert != empty_hash) {
        pipeline_cache.precompile_shader(hash.vert);
    }
    if (hash.frag != empty_hash) {
        pipeline_cache.precompile_shader(hash.frag);
    }

    programs_count_pre_compiled++;
    LOG_INFO("Program Compiled {}/{}", programs_count_pre_compiled, shaders_cache_hashs.size());
}

void VKState::preclose_action() {
#ifndef __SWITCH__
    // make sure we are in a game
    if (shaders_path.empty())
        return;

    pipeline_cache.save_pipeline_cache();
#endif
}

void VKState::wait_gpu_idle() {
    wait_device_idle();
}

BufferTrapping::BufferTrapping(VKState &state)
    : state(state) {}

TrappedBuffer *BufferTrapping::access_buffer(Address addr, uint32_t size, MemState &mem, bool always_trap, bool cover_everything, BufferUse use) {
    // A declared uniform-buffer size may run past the mapped allocation.
    {
        const auto mem_it = state.mapped_memories.lower_bound(addr);
        if (mem_it == state.mapped_memories.end() || static_cast<uint64_t>(mem_it->first) + mem_it->second.size <= addr) {
            LOG_ERROR("Buffer at address {} is not mapped", log_hex(addr));
            temp_buffer.size = 0;
            temp_buffer.extra = ~0U;
            return &temp_buffer;
        }
        const uint32_t available = mem_it->first + mem_it->second.size - addr;
        if (size > available) {
            LOG_WARN_ONCE("Buffer at address {} ({} bytes) runs past its mapped block, copying the {} bytes that are mapped", log_hex(addr), size, available);
            size = available;
#ifdef __SWITCH__
            if (use == BufferUse::Uniform)
                size = std::min(size, SWITCH_MAX_OVERSIZED_UNIFORM_BUFFER);
#endif
        }
    }
#ifdef __SWITCH__
    // Desktop Double Buffer marks cached GPU copies dirty with mprotect faults.
    // Horizon cannot resume that kind of guest write fault. Copying on every
    // draw is not equivalent: it overwrites data produced by Vita shader buffer
    // stores before a later draw can consume it. Compare small guest blocks with
    // the bytes last uploaded instead. Unchanged CPU blocks remain GPU-owned;
    // changed blocks are copied and explicitly flushed for NVK's cached mapping.
    // Base-address lookup on purpose: resolving buffers suballocated inside a
    // mapping walks tracking state this path was never built for.
    auto mem_it = state.mapped_memories.lower_bound(addr);
    if (mem_it == state.mapped_memories.end()
        || static_cast<uint64_t>(mem_it->first) + mem_it->second.size < static_cast<uint64_t>(addr) + size) {
        LOG_ERROR_ONCE("Buffer at address {} is not completely mapped", log_hex(addr));
        return &temp_buffer;
    }

    MappedMemory &mapping = mem_it->second;
    // Imported mappings alias guest memory: nothing to copy, only the CPU
    // cache to clean, or to flush where shader stores may write the range.
    if (std::holds_alternative<ExternalBuffer>(mapping.buffer_impl)) {
        uint8_t *const host = Ptr<uint8_t>(addr).get(mem);
        if (host) {
            if (always_trap)
                armDCacheFlush(host, size);
            else
                armDCacheClean(host, size);
        }
        temp_buffer.size = size;
        temp_buffer.mapped_location = host;
        // Force the index path to recompute its max element every draw.
        temp_buffer.extra = ~0U;
        return &temp_buffer;
    }
    vkutil::Buffer *const gpu_buffer_ptr = std::get_if<vkutil::Buffer>(&mapping.buffer_impl);
    if (!gpu_buffer_ptr) {
        LOG_ERROR_ONCE("Buffer at address {} is in a mapping with no host pointer", log_hex(addr));
        return &temp_buffer;
    }
    vkutil::Buffer &gpu_buffer = *gpu_buffer_ptr;
    if (!gpu_buffer.mapped_data) {
        LOG_ERROR_ONCE("Buffer at address {} is in a mapping with no host pointer", log_hex(addr));
        return &temp_buffer;
    }

    // Not every mapping path sizes the tracking arrays; size them on first use.
    const size_t hash_block_count = (mapping.size + SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE - 1)
        / SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE;
    if (mapping.cpu_block_generation.size() != hash_block_count) {
        mapping.cpu_block_hashes.assign(hash_block_count, 0);
        mapping.cpu_block_hash_valid.assign((hash_block_count + 63) / 64, 0);
        mapping.cpu_block_generation.assign(hash_block_count, 0);
        mapping.cpu_block_change.assign(hash_block_count, 0);
        mapping.checked_end = mapping.checked_begin = 0;
    }

    const uint32_t request_offset = addr - mem_it->first;
    const uint32_t first_block = request_offset / SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE;
    const uint32_t end_offset = request_offset + size;
    const uint32_t end_block = size == 0
        ? first_block
        : (end_offset + SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE - 1) / SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE;

    uint32_t dirty_run_begin = 0;
    bool dirty_run_active = false;

    const auto upload_dirty_run = [&](const uint32_t begin_block, const uint32_t end_block_exclusive) {
        const uint32_t begin = begin_block * SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE;
        const uint32_t end = std::min<uint32_t>(end_block_exclusive * SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE, mapping.size);
        const uint32_t bytes = end - begin;
        auto *const destination = static_cast<uint8_t *>(gpu_buffer.mapped_data) + mapping.buffer_offset + begin;
        const void *const source = Ptr<const void>(mem_it->first + begin).get(mem);
        if (!source)
            return;
        memcpy(destination, source, bytes);
        // Cleaned from the CPU cache before the next submission (clean_pending).
        queue_clean(destination, bytes);
    };

    // Draws and state changes do not let the guest write in between, so one check per
    // generation is enough, as for the textures. A surface about to be copied into
    // this buffer is always checked, or an old CPU write could be uploaded over it
    // later.
    const bool reuse_checks = use != BufferUse::Surface;
    const uint32_t generation = static_cast<uint32_t>(state.texture_cache.hash_generation);
    const bool range_checked = reuse_checks && mapping.checked_generation == generation
        && first_block >= mapping.checked_begin && end_block <= mapping.checked_end;
    if (!range_checked) {
        bool change_counted = false;
        // Compares one block with the bytes last uploaded and queues it for upload
        // when it changed. False when its guest page is not committed.
        const auto check_block = [&](const uint32_t block, const bool always) {
            const uint64_t valid_bit = uint64_t{ 1 } << (block & 63);
            const bool valid = mapping.cpu_block_hash_valid[block / 64] & valid_bit;
            bool committed = true;
            bool changed = false;
            if (always || !reuse_checks || !valid || mapping.cpu_block_generation[block] != generation) {
                const uint32_t block_offset = block * SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE;
                // Skip guest pages with no translation (never committed).
                const void *const guest_block = Ptr<const void>(mem_it->first + block_offset).get(mem);
                committed = guest_block != nullptr;
                if (guest_block) {
                    const uint32_t block_size = std::min<uint32_t>(SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE, mapping.size - block_offset);
#ifdef VITA3K_IDENTITY_MEMORY
                    (always ? hashed_verify_bytes : use == BufferUse::Vertex ? hashed_hot_vertex_bytes : hashed_hot_other_bytes) += block_size;
#endif
                    const uint64_t hash = change_hash(guest_block, block_size);
                    changed = !valid || mapping.cpu_block_hashes[block] != hash;
                    if (changed) {
                        if (!change_counted) {
                            change_count++;
                            change_counted = true;
                        }
                        mapping.cpu_block_hashes[block] = hash;
                        mapping.cpu_block_hash_valid[block / 64] |= valid_bit;
                        mapping.cpu_block_change[block] = change_count;
                        if (!dirty_run_active) {
                            dirty_run_begin = block;
                            dirty_run_active = true;
                        }
                    }
                    mapping.cpu_block_generation[block] = generation;
                }
            }

            // Keep each memcpy inside one guest page. Switch guest allocations are
            // contiguous, but this also remains safe for a mapping at an allocation
            // boundary or any future non-contiguous backing scheme.
            const bool page_ends = ((block + 1) * SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE) % KiB(4) == 0;
            if (dirty_run_active && (!changed || page_ends)) {
                const uint32_t dirty_run_end = changed ? block + 1 : block;
                upload_dirty_run(dirty_run_begin, dirty_run_end);
                dirty_run_active = false;
            }
            return committed;
        };

#ifdef VITA3K_IDENTITY_MEMORY
        if (page_protection) {
            // Guest memory can be write-protected here, and a write to it caught and
            // resumed (mem.cpp write tracking). A page whose every block matches the
            // Vulkan copy is protected and skipped without hashing until the CPU
            // writes it. It is protected before its blocks are compared, so a write
            // during the compare is not lost. A page the game rewrites again and
            // again (a ring of vertex or uniform data) is "hot": hashed once per
            // generation, without a fault and a new protection each time.
            static constexpr uint8_t HOT_WRITES = 3;
            constexpr uint32_t BLOCKS_PER_PAGE = KiB(4) / SWITCH_DOUBLE_BUFFER_HASH_BLOCK_SIZE;
            if (!mapping.page_tracking)
                mapping.page_tracking = std::make_shared<SwitchPageTracking>((mapping.size + KiB(4) - 1) / KiB(4));
            SwitchPageTracking &pages = *mapping.page_tracking;
            const uint32_t first_page = request_offset / KiB(4);
            const uint32_t end_page = size == 0 ? first_page : (end_offset + KiB(4) - 1) / KiB(4);

            uint32_t run_begin = 0;
            bool run_active = false;
            const auto protect_run = [&](const uint32_t begin, const uint32_t end) {
                protected_pages += end - begin;
                add_protect(mem, mem_it->first + begin * KiB(4), (end - begin) * KiB(4), MemPerm::ReadOnly,
                    [tracking = mapping.page_tracking, begin, end](Address, bool) {
                        for (uint32_t page = begin; page < end; page++)
                            tracking->state[page].store(SwitchPageTracking::Written, std::memory_order_relaxed);
                        return true;
                    });
            };
            for (uint32_t page = first_page; page < end_page; page++) {
                const uint8_t page_state = pages.state[page].load(std::memory_order_relaxed);
                bool protect = false;
                if (page_state == SwitchPageTracking::Unknown || page_state == SwitchPageTracking::Written) {
                    if (page_state == SwitchPageTracking::Written && ++pages.writes[page] >= HOT_WRITES) {
                        pages.state[page].store(SwitchPageTracking::Hot, std::memory_order_relaxed);
                    } else {
                        pages.state[page].store(SwitchPageTracking::Verifying, std::memory_order_relaxed);
                        protect = true;
                    }
                }

                if (protect && !run_active) {
                    run_begin = page;
                    run_active = true;
                } else if (!protect && run_active) {
                    protect_run(run_begin, page);
                    run_active = false;
                }
            }
            if (run_active)
                protect_run(run_begin, end_page);

            for (uint32_t page = first_page; page < end_page; page++) {
                const uint8_t page_state = pages.state[page].load(std::memory_order_relaxed);
                if (page_state == SwitchPageTracking::Clean)
                    continue;
                const uint32_t page_begin_block = page * BLOCKS_PER_PAGE;
                const uint32_t page_end_block = std::min<uint32_t>(page_begin_block + BLOCKS_PER_PAGE, static_cast<uint32_t>(hash_block_count));
                // A page about to be called clean is compared whole, without the
                // shortcut: any block of it may be read by a later draw.
                const bool whole = page_state == SwitchPageTracking::Verifying;
                const uint32_t from = whole ? page_begin_block : std::max(page_begin_block, first_block);
                const uint32_t to = whole ? page_end_block : std::min(page_end_block, end_block);
                bool committed = true;
                for (uint32_t block = from; block < to; block++)
                    committed &= check_block(block, whole);
                // Uploads never span pages (check_block), and a whole page can run
                // past the requested range.
                if (dirty_run_active) {
                    upload_dirty_run(dirty_run_begin, to);
                    dirty_run_active = false;
                }
                if (whole) {
                    uint8_t expected = SwitchPageTracking::Verifying;
                    pages.state[page].compare_exchange_strong(expected,
                        committed ? SwitchPageTracking::Clean : SwitchPageTracking::Unknown, std::memory_order_relaxed);
                }
            }
        } else
#endif
            for (uint32_t block = first_block; block < end_block; block++)
                check_block(block, false);
        if (dirty_run_active)
            upload_dirty_run(dirty_run_begin, end_block);

        if (mapping.checked_generation == generation && first_block <= mapping.checked_end && end_block >= mapping.checked_begin) {
            mapping.checked_begin = std::min(mapping.checked_begin, first_block);
            mapping.checked_end = std::max(mapping.checked_end, end_block);
        } else if (mapping.checked_generation != generation || end_block - first_block > mapping.checked_end - mapping.checked_begin) {
            mapping.checked_generation = generation;
            mapping.checked_begin = first_block;
            mapping.checked_end = end_block;
        }
    }

    uint8_t *const mapped_location = static_cast<uint8_t *>(gpu_buffer.mapped_data) + mapping.buffer_offset + request_offset;
    // Uniform buffers, surfaces and vertex streams have nothing to remember.
    if (use != BufferUse::Index) {
        temp_buffer.size = size;
        temp_buffer.extra = ~0U;
        temp_buffer.mapped_location = mapped_location;
        return &temp_buffer;
    }

    auto [tracked_it, switch_is_new] = switch_entries.try_emplace(addr);
    TrappedBuffer &tracked = tracked_it->second;
    if (switch_is_new || tracked.size != size) {
        tracked.extra = ~0U;
    } else if (tracked.extra != ~0U) {
        // the change can have been found while another buffer was checked
        const auto changes = mapping.cpu_block_change.begin();
        if (std::any_of(changes + first_block, changes + end_block, [&](const uint32_t change) { return change > tracked.change_count; }))
            tracked.extra = ~0U;
    }
    tracked.change_count = change_count;
    tracked.size = size;
    tracked.dirty = false;
    tracked.mapped_location = mapped_location;
    return &tracked;
#endif
    const bool is_buffer_small = (size < 3 * KiB(4));

    if (is_buffer_small && always_trap) {
        // overwise we may end up with trapping nothing
        cover_everything = true;
    } else if (is_buffer_small) {
        // not big enough to apply buffer trapping
        auto mem_it = state.mapped_memories.lower_bound(addr);
        if (mem_it == state.mapped_memories.end() || mem_it->first + mem_it->second.size < addr + size) {
            LOG_ERROR("Buffer at address {} is not completely mapped", log_hex(addr));
            return &temp_buffer;
        }

        temp_buffer.size = size;
        temp_buffer.mapped_location = reinterpret_cast<uint8_t *>(std::get<vkutil::Buffer>(mem_it->second.buffer_impl).mapped_data);
        temp_buffer.mapped_location += addr - mem_it->first;
        temp_buffer.extra = ~0;

        memcpy(temp_buffer.mapped_location, Ptr<void>(addr).get(mem), size);
        return &temp_buffer;
    }

    auto it = trapped_buffers.find(addr);
    bool is_new = false;
    if (it != trapped_buffers.end()) {
        // must check if everything match
        TrappedBuffer &buffer = it->second;
        if (!buffer.dirty && buffer.size >= size)
            // nothing to change
            return &it->second;
    } else {
        it = trapped_buffers.emplace(std::piecewise_construct, std::forward_as_tuple(addr), std::forward_as_tuple()).first;
        is_new = true;
    }

    {
        // remove the following overlapping dirty buffers
        auto next_it = it;
        next_it++;
        while (next_it != trapped_buffers.end() && next_it->first < addr + size) {
            if (next_it->second.dirty)
                next_it = trapped_buffers.erase(next_it);
            else
                next_it++;
        }
    }
    it->second.size = size;
    it->second.dirty = false;
    it->second.extra = ~0;

    if (is_new) {
        // we must find the matching mapped buffer
        auto mem_it = state.mapped_memories.lower_bound(addr);
        if (mem_it == state.mapped_memories.end() || mem_it->first + mem_it->second.size < addr + size) {
            LOG_ERROR("Buffer at address {} is not completely mapped", log_hex(addr));
            return &it->second;
        }

        it->second.mapped_location = reinterpret_cast<uint8_t *>(std::get<vkutil::Buffer>(mem_it->second.buffer_impl).mapped_data);
        it->second.mapped_location += addr - mem_it->first;
    }

    Address aligned_addr;
    uint32_t aligned_size;
    if (cover_everything) {
        aligned_addr = align_down(addr, KiB(4));
        aligned_size = align(addr + size, KiB(4)) - aligned_addr;
    } else {
        aligned_addr = align(addr, KiB(4));
        aligned_size = align_down(addr + size - aligned_addr, KiB(4));
    }
    add_protect(mem, aligned_addr, aligned_size, MemPerm::ReadOnly, [it](Address addr, bool write) {
        it->second.dirty = true;
        return true;
    });

    // copy back the data as it was non-existent or dirty
    memcpy(it->second.mapped_location, Ptr<void>(addr).get(mem), size);

    return &it->second;
}

#ifdef __SWITCH__
void BufferTrapping::queue_clean(const void *address, uint32_t size) {
    if (!batched_clean || std::this_thread::get_id() != render_thread) {
        armDCacheClean(const_cast<void *>(address), size);
        return;
    }
    pending_clean.emplace_back(reinterpret_cast<uintptr_t>(address), size);
}

void BufferTrapping::clean_pending() {
    if (pending_clean.empty() || std::this_thread::get_id() != render_thread)
        return;
    std::sort(pending_clean.begin(), pending_clean.end());
    // Ranges closer than this are cleaned as one: cleaning a few clean lines
    // costs less than another call into the kernel.
    static constexpr uintptr_t MERGE_GAP = KiB(4);
    uintptr_t start = pending_clean[0].first;
    uintptr_t end = start + pending_clean[0].second;
    for (size_t i = 1; i < pending_clean.size(); i++) {
        const auto [address, size] = pending_clean[i];
        if (address <= end + MERGE_GAP) {
            end = std::max<uintptr_t>(end, address + size);
            continue;
        }
        armDCacheClean(reinterpret_cast<void *>(start), end - start);
        start = address;
        end = address + size;
    }
    armDCacheClean(reinterpret_cast<void *>(start), end - start);
    pending_clean.clear();
}
#endif

void BufferTrapping::remove_range(Address start, Address end) {
    auto it = trapped_buffers.lower_bound(start);
    while (it != trapped_buffers.end() && it->first < end)
        it = trapped_buffers.erase(it);
#ifdef __SWITCH__
    std::erase_if(switch_entries, [start, end](const auto &entry) { return entry.first >= start && entry.first < end; });
#endif
}

} // namespace renderer::vulkan
