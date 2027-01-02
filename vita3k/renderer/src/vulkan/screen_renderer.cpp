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

#include "renderer/vulkan/screen_renderer.h"
#include "renderer/vulkan/gameshare.h"

#ifdef __SWITCH__
#include "renderer/vulkan/lsfg.h"
#endif
#include "renderer/vulkan/state.h"
#include "util/log.h"
#include "vkutil/vkutil.h"

#include <cstdint>
#include <exception>

#ifdef _WIN32
#include <vulkan/vulkan_win32.h>
#elif defined(__APPLE__)
#include <vkutil/native_surface.h>
#include <vulkan/vulkan_metal.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#if defined(HAVE_X11)
#include <vulkan/vulkan_xlib.h>
#if defined(VK_USE_PLATFORM_XCB_KHR)
#include <vulkan/vulkan_xcb.h>
#endif
#endif
#if defined(HAVE_WAYLAND)
#include <vulkan/vulkan_wayland.h>
#endif
#endif

#ifdef __SWITCH2__
#include <nx2_gameshare.h>
#include <nx2_platform.h>
#endif

#ifdef __ANDROID__
#include <jni.h>

static std::atomic<bool> has_surface{ false };

extern "C" JNIEXPORT void JNICALL
Java_org_vita3k_emulator_EmuSurface_setSurfaceStatus(JNIEnv *, jobject, jboolean surface_present) {
    has_surface.store(surface_present, std::memory_order_release);
}
#endif

namespace renderer::vulkan {

namespace {

bool window_has_drawable_size(const VKState &state) {
    const auto *frame_host = static_cast<const renderer::State &>(state).frame;
    return frame_host->drawable_width() > 0 && frame_host->drawable_height() > 0;
}

} // namespace

#ifdef __ANDROID__
bool has_android_surface() {
    return has_surface.load(std::memory_order_acquire);
}
#endif

ScreenRenderer::ScreenRenderer(VKState &state)
    : state(state)
    , mako_post(*this) {
}

bool ScreenRenderer::create() {
    if (this->surface)
        destroy_surface();

    auto *frame_host = static_cast<renderer::State &>(state).frame;

    const renderer::DisplayHandle display_handle = frame_host->handle();
    bool surface_created = false;

    if (const auto *provider = frame_host->vulkan_surface_provider()) {
        this->surface = vk::SurfaceKHR(provider->create_surface(static_cast<VkInstance>(state.instance)));
        if (!this->surface)
            return false;
        surface_created = true;
    } else if (const auto *handle = std::get_if<renderer::Win32DisplayHandle>(&display_handle)) {
#ifdef _WIN32
        vk::Win32SurfaceCreateInfoKHR create_info{};
        create_info.hinstance = GetModuleHandle(nullptr);
        create_info.hwnd = reinterpret_cast<HWND>(handle->hwnd);
        this->surface = state.instance.createWin32SurfaceKHR(create_info);
        surface_created = true;
#endif
    } else if (const auto *handle = std::get_if<renderer::MacOSDisplayHandle>(&display_handle)) {
#ifdef __APPLE__
        void *metal_layer = get_metal_layer_from_view(handle->view);
        if (!metal_layer) {
            LOG_ERROR("Failed to get CAMetalLayer from NSView");
            return false;
        }

        vk::MetalSurfaceCreateInfoEXT create_info{};
        create_info.pLayer = static_cast<const CAMetalLayer *>(metal_layer);
        this->surface = state.instance.createMetalSurfaceEXT(create_info);
        surface_created = true;
#endif
    } else if (const auto *handle = std::get_if<renderer::WaylandDisplayHandle>(&display_handle)) {
#if defined(HAVE_WAYLAND)
        vk::WaylandSurfaceCreateInfoKHR create_info{};
        create_info.display = static_cast<struct wl_display *>(handle->display);
        create_info.surface = static_cast<struct wl_surface *>(handle->surface);
        this->surface = state.instance.createWaylandSurfaceKHR(create_info);
        surface_created = true;
#endif
    } else if (const auto *handle = std::get_if<renderer::SwitchDisplayHandle>(&display_handle)) {
#ifdef __SWITCH__
        if (!handle->nwindow) {
            LOG_ERROR("Switch NWindow handle is null");
            return false;
        }
        vk::ViSurfaceCreateInfoNN create_info{};
        create_info.window = handle->nwindow;
        this->surface = state.instance.createViSurfaceNN(create_info);
        surface_created = true;
#endif
    } else if (const auto *handle = std::get_if<renderer::X11DisplayHandle>(&display_handle)) {
#if defined(HAVE_X11)
        if (state.linux_surface_type == LinuxSurfaceType::Xlib && handle->display) {
            vk::XlibSurfaceCreateInfoKHR create_info{};
            create_info.dpy = static_cast<Display *>(handle->display);
            create_info.window = static_cast<Window>(handle->window);
            this->surface = state.instance.createXlibSurfaceKHR(create_info);
            surface_created = true;
        }
#if defined(VK_USE_PLATFORM_XCB_KHR)
        else if (state.linux_surface_type == LinuxSurfaceType::Xcb && handle->connection) {
            vk::XcbSurfaceCreateInfoKHR create_info{};
            create_info.connection = static_cast<xcb_connection_t *>(handle->connection);
            create_info.window = static_cast<xcb_window_t>(handle->window);
            this->surface = state.instance.createXcbSurfaceKHR(create_info);
            surface_created = true;
        }
#endif
#endif
    }

    if (!surface_created) {
        LOG_ERROR("Failed to create Vulkan surface from frame host");
        return false;
    }

    if (!this->surface) {
        LOG_ERROR("Failed to create Vulkan surface from native window handle");
        return false;
    }

    return true;
}

bool ScreenRenderer::setup() {
    const auto surface_formats = state.physical_device.getSurfaceFormatsKHR(surface);

    bool surface_format_found = false;

    // check for linear filtering on depth support
    // usefull because some device crashed if it's not supported
    const vk::FormatProperties d24u8_support = state.physical_device.getFormatProperties(vk::Format::eD24UnormS8Uint);
    const vk::FormatProperties d32u8_support = state.physical_device.getFormatProperties(vk::Format::eD32SfloatS8Uint);

    bool support_d24u8 = static_cast<bool>(d24u8_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment);
    bool support_d32u8 = static_cast<bool>(d32u8_support.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment);

    for (const auto &format : surface_formats) {
        // actually we don't care that much because we will just be copying what the game rendered
        // Prefer RGBA8 because the FSR storage-image shader has an rgba8 format qualifier.
        if (format.format == vk::Format::eR8G8B8A8Unorm
            && format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear) {
            surface_format = format;
            surface_format_found = true;
            break;
        }

        // Keep BGRA8 as a fallback for devices without an RGBA8 surface format.
        if (!surface_format_found && format.format == vk::Format::eB8G8R8A8Unorm
            && format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear) {
            surface_format = format;
            surface_format_found = true;
        }
    }
    if (!surface_format_found)
        surface_format = surface_formats[0];

    if (support_d32u8) {
        LOG_INFO_ONCE("Your device support high deep stencil quality");
        state.deep_stencil_use = vk::Format::eD32SfloatS8Uint;
    } else if (support_d24u8) {
        state.deep_stencil_use = vk::Format::eD24UnormS8Uint;
    } else {
        LOG_WARN_ONCE("Your device doesn't support standard deep stencil ");
        // vk::Format::eD16UnormS8Uint didn't support in Android
        state.deep_stencil_use = vk::Format::eD16Unorm;
    }
    constexpr vk::FormatFeatureFlags blit = vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst;
    state.can_scale_depth = (state.physical_device.getFormatProperties(state.deep_stencil_use).optimalTilingFeatures & blit) == blit;
    if (!state.can_scale_depth)
        LOG_WARN_ONCE("The GPU can't scale depth and stencil, so they are not stored to memory with another resolution");

    // preferred order : mailbox > fifo_relaxed > fifo > whatever
    // the only drawback for mailbox is that it draws more power, so maybe on a portable device use something else
    // this one should always be available
    present_mode = vk::PresentModeKHR::eImmediate;
    if (state.is_adreno_stock) {
        // Stock Adreno drivers (notably Adreno 610/685) can stay at ~100% GPU
        // with mailbox and freeze the device. FIFO is guaranteed by the Vulkan
        // spec and throttles presentation to the display refresh rate.
        present_mode = vk::PresentModeKHR::eFifo;
    } else {
        const auto present_modes = state.physical_device.getSurfacePresentModesKHR(surface);
        for (const auto &mode : present_modes) {
            if (mode == vk::PresentModeKHR::eMailbox) {
                present_mode = mode;
                break;
            }

            if (mode == vk::PresentModeKHR::eFifoRelaxed) {
                present_mode = mode;
            }
            if (present_mode == vk::PresentModeKHR::eFifoRelaxed)
                continue;

            if (mode == vk::PresentModeKHR::eFifo) {
                present_mode = mode;
            }
        }
    }
    LOG_INFO("Present mode: {}", vk::to_string(present_mode));

    create_render_pass();

    create_swapchain();

    filter = std::make_unique<BilinearScreenFilter>(*this);
    filter->init();

    return true;
}

void ScreenRenderer::create_swapchain() {
    surface_capabilities = state.physical_device.getSurfaceCapabilitiesKHR(surface);

    if (surface_capabilities.currentExtent.width != std::numeric_limits<uint32_t>::max()) {
        extent = surface_capabilities.currentExtent;
    } else {
        auto *frame_host = static_cast<renderer::State &>(state).frame;
        extent.width = std::clamp<uint32_t>(static_cast<uint32_t>(frame_host->drawable_width()), surface_capabilities.minImageExtent.width, surface_capabilities.maxImageExtent.width);
        extent.height = std::clamp<uint32_t>(static_cast<uint32_t>(frame_host->drawable_height()), surface_capabilities.minImageExtent.height, surface_capabilities.maxImageExtent.height);
    }

    if (extent.width == 0 || extent.height == 0)
        return;

    swapchain_size = surface_capabilities.minImageCount + 1;
    if (surface_capabilities.maxImageCount != 0)
        swapchain_size = std::min(swapchain_size, surface_capabilities.maxImageCount);

#ifdef __SWITCH__
    bool lsfg_compatible = lsfg::is_session_prepared();
#endif

    // Create Swapchain
    {
        vk::ImageUsageFlags surface_usage = vk::ImageUsageFlagBits::eColorAttachment;
        const auto supported_usage = surface_capabilities.supportedUsageFlags;
        const auto swapchain_features = state.physical_device.getFormatProperties(surface_format.format).optimalTilingFeatures;
        const auto rgba_features = state.physical_device.getFormatProperties(vk::Format::eR8G8B8A8Unorm).optimalTilingFeatures;
        if (supported_usage & vk::ImageUsageFlagBits::eTransferDst)
            surface_usage |= vk::ImageUsageFlagBits::eTransferDst;

        // RCAS declares an rgba8 storage image. Other swapchain formats need a blit.
        swapchain_has_storage = surface_format.format == vk::Format::eR8G8B8A8Unorm
            && !state.is_adreno_turnip
            && static_cast<bool>(supported_usage & vk::ImageUsageFlagBits::eStorage)
            && static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eStorageImage);
        if (swapchain_has_storage)
            surface_usage |= vk::ImageUsageFlagBits::eStorage;

        constexpr auto intermediate_features = vk::FormatFeatureFlagBits::eStorageImage | vk::FormatFeatureFlagBits::eSampledImage;
        constexpr auto blit_source_features = vk::FormatFeatureFlagBits::eTransferSrc | vk::FormatFeatureFlagBits::eBlitSrc;
        swapchain_supports_fsr = static_cast<bool>(surface_usage & vk::ImageUsageFlagBits::eTransferDst)
            && static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eTransferDst)
            && (rgba_features & intermediate_features) == intermediate_features
            && (swapchain_has_storage || ((rgba_features & blit_source_features) == blit_source_features && static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eBlitDst)));

#ifdef __SWITCH__
        if (lsfg_compatible) {
            constexpr vk::ImageUsageFlags transfer_usage =
                vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;
            constexpr vk::FormatFeatureFlags transfer_features =
                vk::FormatFeatureFlagBits::eTransferSrc | vk::FormatFeatureFlagBits::eTransferDst;
            const vk::FormatProperties swapchain_properties =
                state.physical_device.getFormatProperties(surface_format.format);
            const vk::FormatProperties rgba_properties =
                state.physical_device.getFormatProperties(vk::Format::eR8G8B8A8Unorm);
            if ((surface_capabilities.supportedUsageFlags & transfer_usage) != transfer_usage
                || (swapchain_properties.optimalTilingFeatures & transfer_features) != transfer_features
                || (rgba_properties.optimalTilingFeatures & transfer_features) != transfer_features) {
                lsfg::disable_session("The VI swapchain does not support LSFG transfer operations");
                lsfg_compatible = false;
            } else {
                surface_usage |= transfer_usage;
                uint32_t desired_count = swapchain_size + 2;
                if (surface_capabilities.maxImageCount != 0)
                    desired_count = std::min(desired_count, surface_capabilities.maxImageCount);
                swapchain_size = desired_count;
                present_mode = vk::PresentModeKHR::eFifo;
            }
        }
#endif

#ifdef __SWITCH2__
        // GameShare's guest screen copies the presented image
        if (supported_usage & vk::ImageUsageFlagBits::eTransferSrc)
            surface_usage |= vk::ImageUsageFlagBits::eTransferSrc;
        swapchain_copyable = static_cast<bool>(surface_usage & vk::ImageUsageFlagBits::eTransferSrc);
#endif

        vk::CompositeAlphaFlagBitsKHR comp_alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
        if (!(surface_capabilities.supportedCompositeAlpha & comp_alpha))
            comp_alpha = vk::CompositeAlphaFlagBitsKHR::eInherit;

        vk::SwapchainCreateInfoKHR swapchain_info{
            .surface = surface,
            .minImageCount = swapchain_size,
            .imageFormat = surface_format.format,
            .imageColorSpace = surface_format.colorSpace,
            .imageExtent = extent,
            .imageArrayLayers = 1,
            .imageUsage = surface_usage,
            .imageSharingMode = vk::SharingMode::eExclusive,
            .preTransform = vk::SurfaceTransformFlagBitsKHR::eIdentity,
            .compositeAlpha = comp_alpha,
            .presentMode = present_mode,
            .clipped = true,
        };

        swapchain = state.device.createSwapchainKHR(swapchain_info);
#ifdef __SWITCH2__
        // (Mesa set its own swap interval with the swapchain, which withdraws
        // the 120 Hz request)
        nx2DisplayReapply();
#endif
    }

    // Get Swapchain Images
    swapchain_images = state.device.getSwapchainImagesKHR(swapchain);
    swapchain_size = swapchain_images.size();

    // Get Image views
    swapchain_views.resize(swapchain_size);
    for (uint32_t i = 0; i < swapchain_size; i++) {
        vk::ImageViewCreateInfo view_info{
            .image = swapchain_images[i],
            .viewType = vk::ImageViewType::e2D,
            .format = surface_format.format,
            .components = vkutil::default_comp_mapping,
            .subresourceRange = vkutil::color_subresource_range
        };

        swapchain_views[i] = state.device.createImageView(view_info);
    }

    swapchain_framebuffers.resize(swapchain_size);
    for (uint32_t i = 0; i < swapchain_size; i++) {
        vk::FramebufferCreateInfo fb_info{
            .renderPass = default_render_pass,
            .width = extent.width,
            .height = extent.height,
            .layers = 1
        };
        fb_info.setAttachments(swapchain_views[i]);

        swapchain_framebuffers[i] = state.device.createFramebuffer(fb_info);
    }

    if (filter) {
        if (filter->get_name() == "FSR" && !swapchain_supports_fsr) {
            set_filter("Bilinear");
        } else if (command_buffers.size() < swapchain_size) {
            // if the swapchain size increased, we need to reset the filter
            std::string filter_name{ filter->get_name() };
            filter.reset();
            set_filter(filter_name);
        } else {
            filter->on_resize();
        }
    }

    mako_post.reset_swapchain();

    create_layout_sync();
    create_surface_image();

#ifdef __SWITCH__
    if (lsfg_compatible && lsfg::is_session_prepared())
        lsfg::register_swapchain(state, swapchain, extent, swapchain_images);
#endif
}

void ScreenRenderer::destroy_swapchain() {
#ifdef __SWITCH__
    lsfg::unregister_swapchain();
#endif
    mako_post.reset_swapchain();
    for (vk::Framebuffer framebuffer : swapchain_framebuffers)
        state.device.destroy(framebuffer);
    swapchain_framebuffers.clear();

    for (vk::ImageView view : swapchain_views)
        state.device.destroy(view);
    swapchain_views.clear();

    if (swapchain) {
        state.device.destroySwapchainKHR(swapchain);
        swapchain = nullptr;
    }
}

void ScreenRenderer::cleanup() {
    state.wait_device_idle();

#ifdef __SWITCH__
    lsfg::unregister_swapchain();
#endif

    mako_post.cleanup();
    filter.reset();

    for (auto &img : vita_surface)
        img.destroy();
    vita_surface.clear();

    vita_surface_staging.clear();

    for (vk::Framebuffer fb : swapchain_framebuffers)
        state.device.destroy(fb);
    swapchain_framebuffers.clear();

    state.device.destroy(default_render_pass);
    default_render_pass = nullptr;
    state.device.destroy(post_filter_render_pass);
    post_filter_render_pass = nullptr;

#ifdef __ANDROID__
    state.device.destroy(stock_adreno_pass);
    stock_adreno_pass = nullptr;
#endif

    for (vk::ImageView view : swapchain_views)
        state.device.destroy(view);
    swapchain_views.clear();

    state.device.destroy(swapchain);
    swapchain = nullptr;

    for (uint32_t i = 0; i <= swapchain_size; i++) {
        if (i != swapchain_size)
            state.device.destroy(fences[i]);

        state.device.destroy(image_acquired_semaphores[i]);
        state.device.destroy(image_ready_semaphores[i]);
    }
    fences.clear();
    image_acquired_semaphores.clear();
    image_ready_semaphores.clear();

    command_buffers.clear();

    destroy_surface();
}

void ScreenRenderer::destroy_surface() {
    const auto *frame_host = static_cast<renderer::State &>(state).frame;
    if (const auto *provider = frame_host->vulkan_surface_provider())
        provider->destroy_surface(static_cast<VkInstance>(state.instance), static_cast<VkSurfaceKHR>(surface));
    else
        state.instance.destroySurfaceKHR(surface);
    surface = nullptr;
}

#ifdef __SWITCH__
// VI may stop releasing swapchain images while the applet is backgrounded or
// exiting. Keep the render thread responsive so session teardown can join it.
// VK_TIMEOUT does not acquire an image or signal the semaphore, so retrying on
// the next flip is safe. RPCS3's Switch path uses the same 100 ms bound.
static constexpr uint64_t next_image_timeout = 100'000'000;
#else
static constexpr uint64_t next_image_timeout = std::numeric_limits<uint64_t>::max();
#endif
static constexpr uint64_t frame_fence_timeout = std::numeric_limits<uint64_t>::max();

bool ScreenRenderer::acquire_swapchain_image() {
    if (!window_has_drawable_size(state)) {
        need_rebuild = true;
        current_cmd_buffer = nullptr;
        swapchain_image_idx = 0xDEADBEAF;
        return false;
    }

    vk::Result acquire_result = vk::Result::eErrorOutOfDateKHR;

    current_frame++;
    if (current_frame == swapchain_size + 1)
        current_frame = 0;

    if (!ensure_swapchain()) {
        current_cmd_buffer = nullptr;
        swapchain_image_idx = 0xDEADBEAF;
        return false;
    }

    if (swapchain)
        acquire_result = state.device.acquireNextImageKHR(swapchain,
            next_image_timeout, image_acquired_semaphores[current_frame], vk::Fence(), &swapchain_image_idx);

    const bool has_acquired_image = acquire_result == vk::Result::eSuccess || acquire_result == vk::Result::eSuboptimalKHR;
    if (!has_acquired_image) {
        if (acquire_result == vk::Result::eTimeout || acquire_result == vk::Result::eNotReady) {
            current_cmd_buffer = nullptr;
            swapchain_image_idx = 0xDEADBEAF;
            return false;
        }
        if (acquire_result == vk::Result::eErrorOutOfDateKHR
            || acquire_result == vk::Result::eErrorSurfaceLostKHR) {
            need_rebuild = true;
            need_surface_recreate = acquire_result == vk::Result::eErrorSurfaceLostKHR;
        } else {
            LOG_WARN("Failed to get next image. Error: {}", vk::to_string(acquire_result));
        }

        current_cmd_buffer = nullptr;
        swapchain_image_idx = 0xDEADBEAF;
        return false;
    }

    if (acquire_result == vk::Result::eSuboptimalKHR)
        need_rebuild = !surface_matches_window_size();

    // wait for the previous frame using this image to finish
    auto result = state.device.waitForFences(fences[swapchain_image_idx], VK_TRUE, frame_fence_timeout);
    if (result != vk::Result::eSuccess) {
        LOG_ERROR("Could not wait for fences.");
        return false;
    }
    state.device.resetFences(fences[swapchain_image_idx]);

    // begin the render command
    current_cmd_buffer = command_buffers[swapchain_image_idx];
    current_cmd_buffer.reset();

    {
        vk::CommandBufferBeginInfo begin_info{
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit
        };
        current_cmd_buffer.begin(begin_info);
    }

    return true;
}

void ScreenRenderer::begin_default_render_pass() {
    vk::RenderPassBeginInfo pass_info{
        .renderPass = default_render_pass,
        .framebuffer = swapchain_framebuffers[swapchain_image_idx],
        .renderArea = {
            .offset = { 0, 0 },
            .extent = extent }
    };
    vk::ClearValue clear_color{
        .color = { std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 1.0f } }
    };
    pass_info.setClearValues(clear_color);
    current_cmd_buffer.beginRenderPass(pass_info, vk::SubpassContents::eInline);
}

void ScreenRenderer::render(vk::ImageView image_view, vk::ImageLayout layout, const Viewport &viewport) {
    if (swapchain_image_idx == ~0 && !acquire_swapchain_image())
        return;

    vk::ImageView active_view = image_view;
    vk::ImageLayout active_layout = layout;
    Viewport active_viewport = viewport;
    bool mako_rendered = false;
    const bool use_mako_smaa = state.mako_smaa_enabled.load(std::memory_order_relaxed);
    const bool use_mako_scaler = state.mako_scaler_enabled.load(std::memory_order_relaxed);
    if (use_mako_smaa || use_mako_scaler) {
        const float sharpness = static_cast<float>(state.mako_scaler_sharpness.load(std::memory_order_relaxed)) / 100.0f;
        mako_rendered = mako_post.apply(use_mako_smaa, use_mako_scaler, sharpness, active_view, active_layout, active_viewport);
    }

    // we need to apply the screen filter at the right moment (before or after we start the render pass depending on it)
    if (!mako_rendered)
        filter->render(true, active_view, active_layout, active_viewport);

    const auto render_pass = (mako_rendered || filter->need_post_processing_render_pass()) ? post_filter_render_pass : default_render_pass;
    vk::RenderPassBeginInfo pass_info{
        .renderPass = render_pass,
        .framebuffer = swapchain_framebuffers[swapchain_image_idx],
        .renderArea = {
            .offset = { 0, 0 },
            .extent = extent }
    };
    vk::ClearValue clear_color{
        .color = { std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 1.0f } }
    };
    pass_info.setClearValues(clear_color);
    current_cmd_buffer.beginRenderPass(pass_info, vk::SubpassContents::eInline);

    if (!mako_rendered)
        filter->render(false, active_view, active_layout, active_viewport);

#ifdef __ANDROID__
    // stock adreno driver bug
    // if there is too much load on the GPU, it just drops any render pass with ImGui graphics in it....
    // I still don't know exactly why
    // so as a partial fix, render the gui and screen in different render passes
    if (state.is_adreno_stock) {
        current_cmd_buffer.endRenderPass();
        pass_info.renderPass = stock_adreno_pass;
        current_cmd_buffer.beginRenderPass(pass_info, vk::SubpassContents::eInline);
    }
#endif
}

void ScreenRenderer::swap_window() {
    if (!current_cmd_buffer) {
        swapchain_image_idx = ~0;
        return;
    }

    // first submit the command buffer
    current_cmd_buffer.endRenderPass();
#ifdef __SWITCH2__
    // GameShare's guest screen gets the frame too (lock order: guest_mutex, then the queue's)
    std::unique_lock<std::mutex> guest_lock(guest_mutex);
    const bool guest_copy = record_guest_copy();
#else
    constexpr bool guest_copy = false;
#endif
    current_cmd_buffer.end();
    vk::SubmitInfo submit_info{};
    std::array<vk::Semaphore, 2> wait_semaphores = { image_acquired_semaphores[current_frame] };
    std::array<vk::PipelineStageFlags, 2> dst_masks
        = { vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eTransfer,
              vk::PipelineStageFlagBits::eTransfer };
    // Presentation may still be waiting on this semaphore after the submit fence signals.
    // Reuse it only when the same swapchain image is acquired again.
    std::array<vk::Semaphore, 2> signal_semaphores = { image_ready_semaphores[swapchain_image_idx] };
#ifdef __SWITCH2__
    if (guest_copy) {
        wait_semaphores[1] = guest_acquired[current_frame % guest_acquired.size()];
        signal_semaphores[1] = guest_rendered[guest_image_idx];
    }
#endif
    submit_info.waitSemaphoreCount = guest_copy ? 2 : 1;
    submit_info.pWaitSemaphores = wait_semaphores.data();
    submit_info.pWaitDstStageMask = dst_masks.data();
    submit_info.signalSemaphoreCount = guest_copy ? 2 : 1;
    submit_info.pSignalSemaphores = signal_semaphores.data();
    submit_info.setCommandBuffers(current_cmd_buffer);

    // then present the surface
    vk::PresentInfoKHR present_info{
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &image_ready_semaphores[swapchain_image_idx],
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &swapchain_image_idx,
    };

    // Image reacquisition synchronizes present-semaphore reuse; keep submit and present adjacent.
#ifdef __SWITCH2__
    vk::PresentInfoKHR guest_present_info{};
    if (guest_copy) {
        guest_present_info.waitSemaphoreCount = 1;
        guest_present_info.pWaitSemaphores = &signal_semaphores[1];
        guest_present_info.swapchainCount = 1;
        guest_present_info.pSwapchains = &guest_swapchain;
        guest_present_info.pImageIndices = &guest_image_idx;
    }
    auto result = state.submit_and_present_general(submit_info,
        fences[swapchain_image_idx], present_info, guest_copy ? &guest_present_info : nullptr);
    guest_lock.unlock();
#else
    auto result = state.submit_and_present_general(submit_info,
        fences[swapchain_image_idx], present_info);
#endif
    if (result == vk::Result::eSuboptimalKHR) {
        need_rebuild = !surface_matches_window_size();
    } else if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eErrorSurfaceLostKHR) {
        need_rebuild = true;
        need_surface_recreate = result == vk::Result::eErrorSurfaceLostKHR;
    } else if (result != vk::Result::eSuccess) {
        LOG_ERROR("Could not present KHR.");
        swapchain_image_idx = ~0;
        current_cmd_buffer = nullptr;
        return;
    }

    swapchain_image_idx = ~0;
    current_cmd_buffer = nullptr;
}

#ifdef __SWITCH2__
bool ScreenRenderer::open_guest_screen(void *window) {
    close_guest_screen();
    std::lock_guard<std::mutex> lock(guest_mutex);
    try {
        vk::ViSurfaceCreateInfoNN surface_info{};
        surface_info.window = window;
        guest_surface = state.instance.createViSurfaceNN(surface_info);
        const vk::SurfaceCapabilitiesKHR caps = state.physical_device.getSurfaceCapabilitiesKHR(guest_surface);
        const auto formats = state.physical_device.getSurfaceFormatsKHR(guest_surface);
        if (!state.physical_device.getSurfaceSupportKHR(state.general_family_index, guest_surface)
            || !(caps.supportedUsageFlags & vk::ImageUsageFlagBits::eTransferDst) || formats.empty()) {
            LOG_ERROR("The GameShare guest's window cannot be presented to");
            destroy_guest_screen();
            return false;
        }
        vk::SurfaceFormatKHR format = formats[0];
        for (const vk::SurfaceFormatKHR &candidate : formats)
            if (candidate.format == vk::Format::eR8G8B8A8Unorm || candidate.format == vk::Format::eB8G8R8A8Unorm) {
                format = candidate;
                break;
            }
        guest_extent = caps.currentExtent;
        if (guest_extent.width == 0xFFFFFFFF || guest_extent.width == 0)
            guest_extent = vk::Extent2D{ 1280, 720 };
        uint32_t image_count = std::max(caps.minImageCount, 3u);
        if (caps.maxImageCount)
            image_count = std::min(image_count, caps.maxImageCount);
        vk::SwapchainCreateInfoKHR swapchain_info{
            .surface = guest_surface,
            .minImageCount = image_count,
            .imageFormat = format.format,
            .imageColorSpace = format.colorSpace,
            .imageExtent = guest_extent,
            .imageArrayLayers = 1,
            .imageUsage = vk::ImageUsageFlagBits::eTransferDst,
            .imageSharingMode = vk::SharingMode::eExclusive,
            .preTransform = caps.currentTransform,
            .compositeAlpha = vk::CompositeAlphaFlagBitsKHR::eOpaque,
            .presentMode = vk::PresentModeKHR::eFifo,
            .clipped = true,
        };
        guest_swapchain = state.device.createSwapchainKHR(swapchain_info);
        guest_images = state.device.getSwapchainImagesKHR(guest_swapchain);
        for (size_t i = 0; i < guest_images.size(); i++)
            guest_rendered.push_back(state.device.createSemaphore(vk::SemaphoreCreateInfo{}));
        for (vk::Semaphore &semaphore : guest_acquired)
            semaphore = state.device.createSemaphore(vk::SemaphoreCreateInfo{});
    } catch (const vk::SystemError &error) {
        LOG_ERROR("The GameShare guest screen could not be made: {}", error.what());
        destroy_guest_screen();
        return false;
    }
    LOG_INFO("GameShare guest screen {}x{}, {} images", guest_extent.width, guest_extent.height, guest_images.size());
    return true;
}

void ScreenRenderer::close_guest_screen() {
    std::lock_guard<std::mutex> lock(guest_mutex);
    if (!guest_surface)
        return;
    state.wait_device_idle();
    destroy_guest_screen();
}

void ScreenRenderer::destroy_guest_screen() {
    for (vk::Semaphore semaphore : guest_rendered)
        state.device.destroySemaphore(semaphore);
    guest_rendered.clear();
    for (vk::Semaphore &semaphore : guest_acquired) {
        if (semaphore)
            state.device.destroySemaphore(semaphore);
        semaphore = nullptr;
    }
    guest_images.clear();
    if (guest_swapchain)
        state.device.destroySwapchainKHR(guest_swapchain);
    guest_swapchain = nullptr;
    if (guest_surface)
        state.instance.destroySurfaceKHR(guest_surface);
    guest_surface = nullptr;
}

bool ScreenRenderer::record_guest_copy() {
    if (!guest_swapchain || !swapchain_copyable || swapchain_image_idx >= swapchain_images.size())
        return false;
    // No image free (the guest's display shows them slower, or is gone): this frame is not copied
    if (!nx2GameShareImageFree(static_cast<int>(guest_images.size())))
        return false;
    uint32_t index = 0;
    const vk::Result acquired = state.device.acquireNextImageKHR(guest_swapchain, 0,
        guest_acquired[current_frame % guest_acquired.size()], vk::Fence(), &index);
    if ((acquired != vk::Result::eSuccess && acquired != vk::Result::eSuboptimalKHR) || index >= guest_images.size())
        return false;
    guest_image_idx = index;

    const vk::Image host = swapchain_images[swapchain_image_idx];
    const vk::Image guest = guest_images[index];
    const vk::ImageSubresourceRange range{ vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 };
    std::array<vk::ImageMemoryBarrier, 2> barriers{
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::ePresentSrcKHR,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = host,
            .subresourceRange = range },
        vk::ImageMemoryBarrier{
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = guest,
            .subresourceRange = range },
    };
    current_cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eTransfer,
        vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, barriers);
    vk::ImageBlit blit{};
    blit.srcSubresource = vk::ImageSubresourceLayers{ vk::ImageAspectFlagBits::eColor, 0, 0, 1 };
    blit.srcOffsets[1] = vk::Offset3D{ static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), 1 };
    blit.dstSubresource = vk::ImageSubresourceLayers{ vk::ImageAspectFlagBits::eColor, 0, 0, 1 };
    blit.dstOffsets[1] = vk::Offset3D{ static_cast<int32_t>(guest_extent.width), static_cast<int32_t>(guest_extent.height), 1 };
    current_cmd_buffer.blitImage(host, vk::ImageLayout::eTransferSrcOptimal, guest, vk::ImageLayout::eTransferDstOptimal,
        blit, vk::Filter::eLinear);
    barriers[0].srcAccessMask = vk::AccessFlagBits::eTransferRead;
    barriers[0].dstAccessMask = {};
    barriers[0].oldLayout = vk::ImageLayout::eTransferSrcOptimal;
    barriers[0].newLayout = vk::ImageLayout::ePresentSrcKHR;
    barriers[1].srcAccessMask = vk::AccessFlagBits::eTransferWrite;
    barriers[1].dstAccessMask = {};
    barriers[1].oldLayout = vk::ImageLayout::eTransferDstOptimal;
    barriers[1].newLayout = vk::ImageLayout::ePresentSrcKHR;
    current_cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eBottomOfPipe,
        {}, {}, {}, barriers);
    return true;
}

bool open_gameshare_screen(renderer::State &state, void *window) {
    return static_cast<VKState &>(state).screen_renderer.open_guest_screen(window);
}

void close_gameshare_screen(renderer::State &state) {
    static_cast<VKState &>(state).screen_renderer.close_guest_screen();
}
#endif

void ScreenRenderer::set_filter(const std::string_view &filter) {
    if (this->filter && filter == this->filter->get_name())
        return;

    this->filter.reset();
    if (filter == "FSR" && swapchain_supports_fsr && state.support_fsr)
        this->filter = std::make_unique<FSRScreenFilter>(*this);
    else if (filter == "SMAA")
        this->filter = std::make_unique<SMAAScreenFilter>(*this);
    else if (filter == "FXAA")
        this->filter = std::make_unique<FXAAScreenFilter>(*this);
    else if (filter == "Bicubic")
        this->filter = std::make_unique<BicubicScreenFilter>(*this);
    else if (filter == "Nearest")
        this->filter = std::make_unique<NearestScreenFilter>(*this);
    else
        this->filter = std::make_unique<BilinearScreenFilter>(*this);

    this->filter->init();
}

void ScreenRenderer::create_layout_sync() {
    if (command_buffers.size() >= swapchain_size)
        return;

    const uint32_t previous_size = command_buffers.size();
    const uint32_t to_add = swapchain_size - previous_size;

    vk::CommandBufferAllocateInfo cmd_buffer_info{
        .commandPool = state.general_command_pool,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = to_add
    };
    auto new_cmd_buffers = state.device.allocateCommandBuffers(cmd_buffer_info);
    command_buffers.insert(command_buffers.end(), new_cmd_buffers.begin(), new_cmd_buffers.end());

    // create fences (in signaled state) and semaphores
    vk::FenceCreateInfo fence_info{
        .flags = vk::FenceCreateFlagBits::eSignaled
    };
    fences.resize(swapchain_size);

    // add one more semaphore for synchronisation reasons
    image_acquired_semaphores.resize(swapchain_size + 1);
    image_ready_semaphores.resize(swapchain_size + 1);
    for (uint32_t i = previous_size; i <= swapchain_size; i++) {
        if (i != swapchain_size)
            fences[i] = state.device.createFence(fence_info);

        image_acquired_semaphores[i] = state.device.createSemaphore({});
        image_ready_semaphores[i] = state.device.createSemaphore({});
    }
}

void ScreenRenderer::create_render_pass() {
    vk::AttachmentDescription color_attachment{
        .format = surface_format.format,
        .samples = vk::SampleCountFlagBits::e1,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
        .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
        .initialLayout = vk::ImageLayout::eUndefined,
        .finalLayout = vk::ImageLayout::ePresentSrcKHR
    };
    vk::AttachmentReference attachment_ref{
        .attachment = 0,
        .layout = vk::ImageLayout::eColorAttachmentOptimal
    };
    vk::SubpassDescription subpass{
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics
    };
    subpass.setColorAttachments(attachment_ref);

    vk::SubpassDependency dependency{
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eComputeShader,
        .dstStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlags(),
        // don't forget blending
        .dstAccessMask = vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite
    };

    vk::RenderPassCreateInfo pass_info{};
    pass_info.setAttachments(color_attachment);
    pass_info.setSubpasses(subpass);
    pass_info.setDependencies(dependency);

    default_render_pass = state.device.createRenderPass(pass_info);

    // renderpass after post processing filter
    dependency.srcStageMask |= vk::PipelineStageFlagBits::eTransfer;
    dependency.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite;
    color_attachment
        .setLoadOp(vk::AttachmentLoadOp::eLoad)
        .setInitialLayout(vk::ImageLayout::eGeneral);
    post_filter_render_pass = state.device.createRenderPass(pass_info);

#ifdef __ANDROID__
    if (state.is_adreno_stock) {
        // used to fix an adreno driver bug
        color_attachment.setInitialLayout(vk::ImageLayout::ePresentSrcKHR);
        stock_adreno_pass = state.device.createRenderPass(pass_info);
    }
#endif
}

void ScreenRenderer::create_surface_image() {
    vita_surface.resize(swapchain_size);

    vita_surface_staging.resize(swapchain_size);
}

bool ScreenRenderer::ensure_swapchain() {
    if (!window_has_drawable_size(state))
        return false;

    if (!need_rebuild && !need_surface_recreate && swapchain && surface_matches_window_size())
        return true;

    if (!rebuild_swapchain_if_visible()) {
        need_rebuild = true;
        return false;
    }

    need_rebuild = false;
    need_surface_recreate = false;
    return true;
}

bool ScreenRenderer::rebuild_swapchain_if_visible() {
    if (!window_has_drawable_size(state))
        return false;

    // getSurfaceCapabilitiesKHR and createSwapchainKHR throw straight back out on
    // a lost surface. Horizon drops the applet's surface on HOME, sleep and exit,
    // so an uncaught one terminates the process during teardown. ensure_swapchain()
    // already retries a failed rebuild on the next frame.
    try {
        state.wait_device_idle();
        destroy_swapchain();

#ifdef __ANDROID__
        if (!create())
            return false;
#else
        if (need_surface_recreate && !create())
            return false;
#endif

        create_swapchain();
    } catch (const vk::SystemError &error) {
        LOG_WARN_ONCE("Swapchain rebuild failed: {}", error.what());
        return false;
    }

    return static_cast<bool>(swapchain);
}

bool ScreenRenderer::surface_matches_window_size() {
    auto *frame_host = static_cast<renderer::State &>(state).frame;
    if (frame_host->drawable_width() == 0 || frame_host->drawable_height() == 0)
        return true;

    return extent.width == static_cast<uint32_t>(frame_host->drawable_width())
        && extent.height == static_cast<uint32_t>(frame_host->drawable_height());
}

} // namespace renderer::vulkan
