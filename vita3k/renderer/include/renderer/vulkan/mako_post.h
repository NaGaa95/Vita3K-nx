// SPDX-License-Identifier: GPL-3.0-or-later
//
// Open MAKO Spatial Scaler (GPL-3.0-or-later) and SMAA 1x HIGH (MIT) compute
// post-processing for Vulkan. Completely independent of Lossless.dll.

#pragma once

#include <vkutil/objects.h>

#include <cstdint>
#include <vector>

namespace renderer::vulkan {

class ScreenRenderer;
struct Viewport;

class MakoPostProcessor {
public:
    explicit MakoPostProcessor(ScreenRenderer &screen)
        : screen(screen) {}
    ~MakoPostProcessor();

    // Runs optional MAKO SMAA 1x (updating `image_view` and `layout`) and optional MAKO Spatial
    // Scaler (writing into an intermediate image, clearing the active swapchain image, blitting
    // to the letterboxed frame rect, and transitioning the swapchain image to eGeneral for
    // `post_filter_render_pass`). Returns true iff the scaler already populated the swapchain.
    bool apply(bool enable_smaa, bool enable_scaler, float sharpness,
        vk::ImageView &image_view, vk::ImageLayout &layout, Viewport &viewport);

    // The GPU must be idle when called.
    void reset_swapchain();
    void cleanup();

private:
    ScreenRenderer &screen;

    bool base_attempted = false;
    bool base_ok = false;
    bool scale_pipeline_ok = false;
    bool smaa_pipelines_ok = false;
    bool swapchain_can_blit = false;
    bool swapchain_can_copy = false;
    bool swapchain_can_storage = false;
    bool swapchain_ready = false;
    uint32_t allocated_swapchain_size = 0;

    vk::Sampler linear_sampler;
    vk::Sampler point_sampler;

    vk::ShaderModule scale_shader;
    vk::ShaderModule smaa_edges_shader;
    vk::ShaderModule smaa_weights_shader;
    vk::ShaderModule smaa_blend_shader;

    vk::DescriptorSetLayout scale_set_layout;
    vk::DescriptorSetLayout smaa_edges_set_layout;
    vk::DescriptorSetLayout smaa_weights_set_layout;
    vk::DescriptorSetLayout smaa_blend_set_layout;

    vk::PipelineLayout scale_pipeline_layout;
    vk::PipelineLayout smaa_edges_pipeline_layout;
    vk::PipelineLayout smaa_weights_pipeline_layout;
    vk::PipelineLayout smaa_blend_pipeline_layout;

    vk::Pipeline scale_pipeline;
    vk::Pipeline smaa_edges_pipeline;
    vk::Pipeline smaa_weights_pipeline;
    vk::Pipeline smaa_blend_pipeline;

    vkutil::Image area_tex;
    vkutil::Image search_tex;
    vkutil::Buffer area_staging;
    vkutil::Buffer search_staging;
    bool luts_uploaded = false;

    vk::DescriptorPool descriptor_pool;
    std::vector<vk::DescriptorSet> scale_sets;
    std::vector<vk::DescriptorSet> smaa_edges_sets;
    std::vector<vk::DescriptorSet> smaa_weights_sets;
    std::vector<vk::DescriptorSet> smaa_blend_sets;

    std::vector<vkutil::Image> smaa_edges_images;
    std::vector<vkutil::Image> smaa_weights_images;
    std::vector<vkutil::Image> smaa_output_images;
    std::vector<vkutil::Image> scale_output_images;

    bool ensure_base();
    bool ensure_swapchain_resources();
    void ensure_luts_uploaded(vk::CommandBuffer cmd);
    static void ensure_rw_image(vkutil::Image &img, uint32_t width, uint32_t height, vk::ImageUsageFlags usage);
};

} // namespace renderer::vulkan
