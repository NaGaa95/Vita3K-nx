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

#include "renderer/vulkan/screen_filters.h"
#include "renderer/vulkan/screen_renderer.h"

#include "renderer/vulkan/state.h"

#include "renderer/AreaTex.h"
#include "renderer/SearchTex.h"

#include <algorithm>
#include <cmath>

namespace renderer::vulkan {

ScreenFilter::ScreenFilter(ScreenRenderer &screen_renderer)
    : screen(screen_renderer) {}

struct screen_vertex {
    float pos[3];
    float uv[2];
};

static constexpr size_t screen_vertex_size = sizeof(screen_vertex);
static constexpr uint32_t screen_vertex_count = 4;

using screen_vertices_t = screen_vertex[screen_vertex_count];

SinglePassScreenFilter::SinglePassScreenFilter(ScreenRenderer &screen)
    : ScreenFilter(screen) {}

SinglePassScreenFilter::~SinglePassScreenFilter() {
    vk::Device device = screen.state.device;
    // this will only happen when the user changes the option in the GUI, we can afford to waitIdle
    screen.state.wait_device_idle();
    device.destroy(pipeline);
    device.destroy(pipeline_layout);
    device.destroy(descriptor_pool);
    device.destroy(descriptor_set_layout);
    device.destroy(fragment_shader);
    device.destroy(vertex_shader);

    device.destroy(sampler);
}

void SinglePassScreenFilter::create_layout_sync() {
    vk::Device device = screen.state.device;

    vk::DescriptorSetLayoutBinding sampler_layout_binding{
        .binding = 0,
        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eFragment,
    };
    vk::DescriptorSetLayoutCreateInfo descriptor_info{};
    descriptor_info.setBindings(sampler_layout_binding);
    descriptor_set_layout = device.createDescriptorSetLayout(descriptor_info);

    vk::DescriptorPoolSize pool_size{
        .type = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = screen.swapchain_size
    };
    vk::DescriptorPoolCreateInfo pool_info{
        .maxSets = screen.swapchain_size,
    };
    pool_info.setPoolSizes(pool_size);
    descriptor_pool = device.createDescriptorPool(pool_info);

    vk::DescriptorSetAllocateInfo descr_set_info{
        .descriptorPool = descriptor_pool,
    };
    std::vector<vk::DescriptorSetLayout> descr_set_layouts(screen.swapchain_size, descriptor_set_layout);
    descr_set_info.setSetLayouts(descr_set_layouts);
    descriptor_sets = device.allocateDescriptorSets(descr_set_info);

    vk::PipelineLayoutCreateInfo layout_info{};
    layout_info.setSetLayouts(descriptor_set_layout);
    // add push constant for fxaa pipeline, not used by the normal pipeline
    vk::PushConstantRange push_constant{
        .stageFlags = vk::ShaderStageFlagBits::eFragment,
        .offset = 0,
        .size = 2 * sizeof(float),
    };
    layout_info.setPushConstantRanges(push_constant);
    pipeline_layout = device.createPipelineLayout(layout_info);

    // create vao
    vao.size = sizeof(screen_vertices_t) * screen.swapchain_size;
    vao.init_buffer(vk::BufferUsageFlagBits::eVertexBuffer, vkutil::vma_mapped_alloc);

    // create and zero-fill uvs
    last_uvs.resize(screen.swapchain_size);
    std::ranges::fill(last_uvs, std::array<float, 4>());
}

void SinglePassScreenFilter::create_graphics_pipeline() {
    // create shader modules

    fs::path builtin_shaders_path = screen.state.static_assets / "shaders-builtin/vulkan";
    const auto vertex_shader_path = builtin_shaders_path / get_vertex_name();
    const auto fragment_shader_path = builtin_shaders_path / get_fragment_name();

    vertex_shader = vkutil::load_shader(screen.state.device, vertex_shader_path);
    fragment_shader = vkutil::load_shader(screen.state.device, fragment_shader_path);
    vk::PipelineShaderStageCreateInfo vert_info{
        .stage = vk::ShaderStageFlagBits::eVertex,
        .module = vertex_shader,
        .pName = "main"
    };
    vk::PipelineShaderStageCreateInfo frag_info{
        .stage = vk::ShaderStageFlagBits::eFragment,
        .module = fragment_shader,
        .pName = "main"
    };
    std::array<vk::PipelineShaderStageCreateInfo, 2> shader_stages = { vert_info, frag_info };

    vk::VertexInputBindingDescription binding_descr{
        .binding = 0,
        .stride = screen_vertex_size,
        .inputRate = vk::VertexInputRate::eVertex
    };
    std::array<vk::VertexInputAttributeDescription, 2> attr_descr;
    // pos
    attr_descr[0] = vk::VertexInputAttributeDescription{
        .location = 0,
        .binding = 0,
        .format = vk::Format::eR32G32B32Sfloat,
        .offset = offsetof(screen_vertex, pos)
    };
    // uv
    attr_descr[1] = vk::VertexInputAttributeDescription{
        .location = 1,
        .binding = 0,
        .format = vk::Format::eR32G32Sfloat,
        .offset = offsetof(screen_vertex, uv)
    };
    vk::PipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.setVertexBindingDescriptions(binding_descr);
    vertex_input.setVertexAttributeDescriptions(attr_descr);

    vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = vk::PrimitiveTopology::eTriangleStrip
    };
    vk::PipelineViewportStateCreateInfo viewport_state{
        .viewportCount = 1,
        .scissorCount = 1
    };
    vk::PipelineRasterizationStateCreateInfo rasterizer{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eClockwise,
        .lineWidth = 1.0f
    };
    vk::PipelineMultisampleStateCreateInfo multisampling{
        .rasterizationSamples = vk::SampleCountFlagBits::e1
    };
    vk::PipelineColorBlendAttachmentState blend_attachment{
        .blendEnable = VK_FALSE,
        .colorWriteMask = vkutil::default_color_mask
    };
    vk::PipelineColorBlendStateCreateInfo color_blending{};
    color_blending.setAttachments(blend_attachment);

    // dynamic scissor and viewport are used, in case the extent changes
    static vk::DynamicState dynamic_states[] = {
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor
    };
    vk::PipelineDynamicStateCreateInfo dynamic_info{};
    dynamic_info.setDynamicStates(dynamic_states);

    vk::GraphicsPipelineCreateInfo pipeline_info{
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterizer,
        .pMultisampleState = &multisampling,
        .pColorBlendState = &color_blending,
        .pDynamicState = &dynamic_info,
        .layout = pipeline_layout,
        .renderPass = screen.default_render_pass,
        .subpass = 0
    };
    pipeline_info.setStages(shader_stages);

    const auto result = screen.state.device.createGraphicsPipeline(VK_NULL_HANDLE, pipeline_info);
    if (result.result != vk::Result::eSuccess) {
        LOG_CRITICAL("Failed to create pipeline.");
    }
    pipeline = result.value;
}

std::string_view SinglePassScreenFilter::get_vertex_name() {
    return "render_main.vert.spv";
}

std::string_view SinglePassScreenFilter::get_fragment_name() {
    return "render_main.frag.spv";
}

void SinglePassScreenFilter::init() {
    create_layout_sync();
    create_graphics_pipeline();
    this->sampler = create_sampler();
}

void SinglePassScreenFilter::render(bool is_pre_renderpass, vk::ImageView src_img, vk::ImageLayout src_layout, const Viewport &viewport) {
    if (is_pre_renderpass) {
        std::array<float, 4> uvs = {
            viewport.offset_x / static_cast<float>(viewport.texture_width),
            viewport.offset_y / static_cast<float>(viewport.texture_height),
            (viewport.offset_x + viewport.width) / static_cast<float>(viewport.texture_width),
            (viewport.offset_y + viewport.height) / static_cast<float>(viewport.texture_height)
        };

        // if necessary update vao (should not happen often)
        if (uvs != last_uvs[screen.swapchain_image_idx]) {
            screen_vertices_t vertex_buffer_data = {
                { { 1.f, -1.f, 0.0f }, { 1.f, 0.f } },
                { { -1.f, -1.f, 0.0f }, { 0.f, 0.f } },
                { { 1.f, 1.f, 0.0f }, { 1.f, 1.f } },
                { { -1.f, 1.f, 0.0f }, { 0.f, 1.f } },
            };
            vertex_buffer_data[0].uv[0] = uvs[2];
            vertex_buffer_data[0].uv[1] = uvs[1];

            vertex_buffer_data[1].uv[0] = uvs[0];
            vertex_buffer_data[1].uv[1] = uvs[1];

            vertex_buffer_data[2].uv[0] = uvs[2];
            vertex_buffer_data[2].uv[1] = uvs[3];

            vertex_buffer_data[3].uv[0] = uvs[0];
            vertex_buffer_data[3].uv[1] = uvs[3];

            // acquire_swapchain_image already waited for this buffer.
            memcpy(static_cast<uint8_t *>(vao.mapped_data) + screen.swapchain_image_idx * sizeof(screen_vertices_t),
                &vertex_buffer_data, sizeof(screen_vertices_t));
            last_uvs[screen.swapchain_image_idx] = uvs;
        }

        return;
    }

    {
        // update descriptor set
        vk::DescriptorImageInfo descr_image_info{
            .sampler = sampler,
            .imageView = src_img,
            .imageLayout = src_layout,
        };
        vk::WriteDescriptorSet write_descr{
            .dstSet = descriptor_sets[screen.swapchain_image_idx],
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        };
        write_descr.setImageInfo(descr_image_info);
        screen.state.device.updateDescriptorSets(write_descr, {});

        // set viewport and scissor
        vk::Rect2D vk_scissor{
            .offset = { 0, 0 },
            .extent = screen.extent
        };
        screen.current_cmd_buffer.setScissor(0, vk_scissor);
        vk::Viewport vk_viewport{
            .minDepth = 0.0f,
            .maxDepth = 1.0f
        };
        const DisplayRect rect = screen.state.display_rect(screen.frame_aspect, screen.extent.width, screen.extent.height);
        vk_viewport.x = rect.x;
        vk_viewport.y = rect.y;
        vk_viewport.width = rect.w;
        vk_viewport.height = rect.h;
        screen.current_cmd_buffer.setViewport(0, vk_viewport);
    }

    {
        vk::DeviceSize offset = screen.swapchain_image_idx * sizeof(screen_vertices_t);
        screen.current_cmd_buffer.bindVertexBuffers(0, vao.buffer, offset);

        screen.current_cmd_buffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        screen.current_cmd_buffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline_layout, 0, descriptor_sets[screen.swapchain_image_idx], {});

        std::array<float, 2> inv_size = { 1.f / viewport.texture_width, 1.f / viewport.texture_height };
        screen.current_cmd_buffer.pushConstants(pipeline_layout, vk::ShaderStageFlagBits::eFragment, 0, 2 * sizeof(float), inv_size.data());

        screen.current_cmd_buffer.draw(4, 1, 0, 0);
    }
}

vk::Sampler NearestScreenFilter::create_sampler() {
    vk::SamplerCreateInfo sampler_info{
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    };
    return screen.state.device.createSampler(sampler_info);
}

std::string_view BilinearScreenFilter::get_fragment_name() {
    return "render_main_bilinear.frag.spv";
}

vk::Sampler BilinearScreenFilter::create_sampler() {
    vk::SamplerCreateInfo sampler_info{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    };
    return screen.state.device.createSampler(sampler_info);
}

std::string_view BicubicScreenFilter::get_fragment_name() {
    return "render_main_bicubic.frag.spv";
}

vk::Sampler BicubicScreenFilter::create_sampler() {
    vk::SamplerCreateInfo sampler_info{
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    };
    return screen.state.device.createSampler(sampler_info);
}

std::string_view FXAAScreenFilter::get_fragment_name() {
    return "render_main_fxaa.frag.spv";
}

vk::Sampler FXAAScreenFilter::create_sampler() {
    vk::SamplerCreateInfo sampler_info{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    };
    return screen.state.device.createSampler(sampler_info);
}

// ---------------------------------------------------------------------------
// SMAA 1x (Subpixel Morphological Anti-Aliasing)
//
// Three graphics passes:
//   1. edge detection        -> edges image    (offscreen, source resolution)
//   2. blending weight calc   -> blend image    (offscreen, reads edges+Area+Search)
//   3. neighborhood blending  -> swapchain      (reads source color + blend image)
//
// Passes 1 & 2 run in the pre-renderpass phase into our own render pass.
// Pass 3 runs inside the main swapchain render pass like the single-pass
// filters, so need_post_processing_render_pass() stays false (default) and the
// default render pass clears the swapchain for us.
//
// All passes run at the source texture resolution and address the whole source
// in [0,1]; only pass 3 narrows the UVs to the content sub-region, so colorTex
// and blendTex line up under a single texcoord.
//
// Shader binding contract (matches the smaa_*.vert/frag wrappers around SMAA.hlsl):
//   push_constant   : vec4 rt_metrics = (1/w, 1/h, w, h), stages vertex+fragment
//   vertex inputs   : loc0 = vec3 position (xy NDC), loc1 = vec2 uv
//   edge set        : binding0 = colorTex (linear/clamp)
//   blend set       : binding0 = edgesTex (linear), binding1 = areaTex (linear),
//                     binding2 = searchTex (point)
//   neighborhood set: binding0 = colorTex (linear), binding1 = blendTex (linear)
// ---------------------------------------------------------------------------

struct SMAAConstant {
    float rt_metrics[4]; // 1/w, 1/h, w, h
};

SMAAScreenFilter::~SMAAScreenFilter() {
    vk::Device device = screen.state.device;
    device.waitIdle();

    destroy_targets();

    area_tex.destroy();
    search_tex.destroy();

    device.destroy(edge_pipeline);
    device.destroy(blend_pipeline);
    device.destroy(neighborhood_pipeline);

    device.destroy(edge_pipeline_layout);
    device.destroy(blend_pipeline_layout);
    device.destroy(neighborhood_pipeline_layout);

    device.destroy(descriptor_pool);
    device.destroy(edge_set_layout);
    device.destroy(blend_set_layout);
    device.destroy(neighborhood_set_layout);

    device.destroy(edge_vertex_shader);
    device.destroy(edge_fragment_shader);
    device.destroy(blend_vertex_shader);
    device.destroy(blend_fragment_shader);
    device.destroy(neighborhood_vertex_shader);
    device.destroy(neighborhood_fragment_shader);

    device.destroy(offscreen_render_pass);

    device.destroy(linear_sampler);
    device.destroy(point_sampler);
}

void SMAAScreenFilter::create_samplers() {
    vk::Device device = screen.state.device;

    vk::SamplerCreateInfo linear_info{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    };
    linear_sampler = device.createSampler(linear_info);

    vk::SamplerCreateInfo point_info{
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    };
    point_sampler = device.createSampler(point_info);
}

void SMAAScreenFilter::create_render_pass() {
    // single RGBA8 color attachment, used by both the edge and the blend pass
    vk::AttachmentDescription color_attachment{
        .format = vk::Format::eR8G8B8A8Unorm,
        .samples = vk::SampleCountFlagBits::e1,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
        .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
        .initialLayout = vk::ImageLayout::eUndefined,
        .finalLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
    };
    vk::AttachmentReference color_ref{
        .attachment = 0,
        .layout = vk::ImageLayout::eColorAttachmentOptimal,
    };
    vk::SubpassDescription subpass{
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
    };
    subpass.setColorAttachments(color_ref);

    // make the written attachment visible to later fragment-shader reads
    // (blend reads edges, neighborhood reads blend)
    vk::SubpassDependency dependency{
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
        .dstStageMask = vk::PipelineStageFlagBits::eFragmentShader,
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eShaderRead,
    };

    vk::RenderPassCreateInfo pass_info{};
    pass_info.setAttachments(color_attachment);
    pass_info.setSubpasses(subpass);
    pass_info.setDependencies(dependency);
    offscreen_render_pass = screen.state.device.createRenderPass(pass_info);
}

void SMAAScreenFilter::load_shaders() {
    // one module per stage, each compiled from SMAA.hlsl with a thin GLSL wrapper
    const fs::path p = screen.state.static_assets / "shaders-builtin/vulkan";

    // load_shader returns a null module when the file is missing, which would only
    // blow up much later inside createGraphicsPipeline, so report it here instead
    auto load = [&](const char *name) {
        vk::ShaderModule module = vkutil::load_shader(screen.state.device, p / name);
        if (!module)
            LOG_CRITICAL("Could not load SMAA shader {}", name);
        return module;
    };

    edge_vertex_shader = load("smaa_edge.vert.spv");
    edge_fragment_shader = load("smaa_edge.frag.spv");
    blend_vertex_shader = load("smaa_blend.vert.spv");
    blend_fragment_shader = load("smaa_blend.frag.spv");
    neighborhood_vertex_shader = load("smaa_neighborhood.vert.spv");
    neighborhood_fragment_shader = load("smaa_neighborhood.frag.spv");
}

void SMAAScreenFilter::create_lut_textures() {
    vk::Device device = screen.state.device;

    auto upload = [&](vkutil::Image &img, vk::Format format, uint32_t w, uint32_t h,
                      const void *data, vk::DeviceSize size) {
        img.format = format;
        img.width = w;
        img.height = h;
        img.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);

        vkutil::Buffer staging(size);
        staging.init_buffer(vk::BufferUsageFlagBits::eTransferSrc, vkutil::vma_mapped_alloc);
        memcpy(staging.mapped_data, data, size);

        vk::CommandBuffer cmd = vkutil::create_single_time_command(device, screen.state.general_command_pool);

        img.transition_to_discard(cmd, vkutil::ImageLayout::TransferDst);
        vk::BufferImageCopy region{
            .bufferOffset = 0,
            .bufferRowLength = w,
            .bufferImageHeight = h,
            .imageSubresource = vkutil::color_subresource_layer,
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { w, h, 1 },
        };
        cmd.copyBufferToImage(staging.buffer, img.image, vk::ImageLayout::eTransferDstOptimal, region);
        img.transition_to(cmd, vkutil::ImageLayout::SampledImage);

        vkutil::end_single_time_command(device, screen.state.general_queue, screen.state.general_command_pool, cmd);
        staging.destroy();
    };

    upload(area_tex, vk::Format::eR8G8Unorm, AREATEX_WIDTH, AREATEX_HEIGHT,
        areaTexBytes, static_cast<vk::DeviceSize>(AREATEX_SIZE));
    upload(search_tex, vk::Format::eR8Unorm, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
        searchTexBytes, static_cast<vk::DeviceSize>(SEARCHTEX_SIZE));
}

void SMAAScreenFilter::create_descriptors() {
    vk::Device device = screen.state.device;
    const uint32_t n = screen.swapchain_size;

    auto make_layout = [&](uint32_t count) {
        std::vector<vk::DescriptorSetLayoutBinding> bindings(count);
        for (uint32_t i = 0; i < count; i++) {
            bindings[i] = vk::DescriptorSetLayoutBinding{
                .binding = i,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eFragment,
            };
        }
        vk::DescriptorSetLayoutCreateInfo info{};
        info.setBindings(bindings);
        return device.createDescriptorSetLayout(info);
    };

    edge_set_layout = make_layout(1);
    blend_set_layout = make_layout(3);
    neighborhood_set_layout = make_layout(2);

    // (1 + 3 + 2) combined image samplers per swapchain image
    vk::DescriptorPoolSize pool_size{
        .type = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = n * 6,
    };
    vk::DescriptorPoolCreateInfo pool_info{ .maxSets = n * 3 };
    pool_info.setPoolSizes(pool_size);
    descriptor_pool = device.createDescriptorPool(pool_info);

    auto alloc_sets = [&](vk::DescriptorSetLayout layout) {
        std::vector<vk::DescriptorSetLayout> layouts(n, layout);
        vk::DescriptorSetAllocateInfo info{ .descriptorPool = descriptor_pool };
        info.setSetLayouts(layouts);
        return device.allocateDescriptorSets(info);
    };

    edge_sets = alloc_sets(edge_set_layout);
    blend_sets = alloc_sets(blend_set_layout);
    neighborhood_sets = alloc_sets(neighborhood_set_layout);
}

vk::Pipeline SMAAScreenFilter::build_pipeline(vk::ShaderModule vertex_shader, vk::ShaderModule fragment_shader,
    vk::PipelineLayout layout, vk::RenderPass render_pass) {
    std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex, .module = vertex_shader, .pName = "main" },
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment, .module = fragment_shader, .pName = "main" },
    };

    // reuse the file-local screen_vertex layout (pos vec3 @0, uv vec2 @12)
    vk::VertexInputBindingDescription binding_descr{
        .binding = 0,
        .stride = screen_vertex_size,
        .inputRate = vk::VertexInputRate::eVertex,
    };
    std::array<vk::VertexInputAttributeDescription, 2> attr_descr = {
        vk::VertexInputAttributeDescription{
            .location = 0, .binding = 0, .format = vk::Format::eR32G32B32Sfloat, .offset = offsetof(screen_vertex, pos) },
        vk::VertexInputAttributeDescription{
            .location = 1, .binding = 0, .format = vk::Format::eR32G32Sfloat, .offset = offsetof(screen_vertex, uv) },
    };
    vk::PipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.setVertexBindingDescriptions(binding_descr);
    vertex_input.setVertexAttributeDescriptions(attr_descr);

    vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = vk::PrimitiveTopology::eTriangleStrip,
    };
    vk::PipelineViewportStateCreateInfo viewport_state{ .viewportCount = 1, .scissorCount = 1 };
    vk::PipelineRasterizationStateCreateInfo rasterizer{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eClockwise,
        .lineWidth = 1.0f,
    };
    vk::PipelineMultisampleStateCreateInfo multisampling{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    vk::PipelineColorBlendAttachmentState blend_attachment{
        .blendEnable = VK_FALSE,
        .colorWriteMask = vkutil::default_color_mask,
    };
    vk::PipelineColorBlendStateCreateInfo color_blending{};
    color_blending.setAttachments(blend_attachment);

    static vk::DynamicState dynamic_states[] = {
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    };
    vk::PipelineDynamicStateCreateInfo dynamic_info{};
    dynamic_info.setDynamicStates(dynamic_states);

    vk::GraphicsPipelineCreateInfo pipeline_info{
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterizer,
        .pMultisampleState = &multisampling,
        .pColorBlendState = &color_blending,
        .pDynamicState = &dynamic_info,
        .layout = layout,
        .renderPass = render_pass,
        .subpass = 0,
    };
    pipeline_info.setStages(stages);

    const auto result = screen.state.device.createGraphicsPipeline(VK_NULL_HANDLE, pipeline_info);
    if (result.result != vk::Result::eSuccess)
        LOG_CRITICAL("Failed to create SMAA pipeline.");
    return result.value;
}

void SMAAScreenFilter::create_pipelines() {
    vk::Device device = screen.state.device;

    auto make_pipeline_layout = [&](vk::DescriptorSetLayout set_layout) {
        vk::PipelineLayoutCreateInfo info{};
        info.setSetLayouts(set_layout);
        vk::PushConstantRange range{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = sizeof(SMAAConstant),
        };
        info.setPushConstantRanges(range);
        return device.createPipelineLayout(info);
    };

    edge_pipeline_layout = make_pipeline_layout(edge_set_layout);
    blend_pipeline_layout = make_pipeline_layout(blend_set_layout);
    neighborhood_pipeline_layout = make_pipeline_layout(neighborhood_set_layout);

    edge_pipeline = build_pipeline(edge_vertex_shader, edge_fragment_shader,
        edge_pipeline_layout, offscreen_render_pass);
    blend_pipeline = build_pipeline(blend_vertex_shader, blend_fragment_shader,
        blend_pipeline_layout, offscreen_render_pass);
    neighborhood_pipeline = build_pipeline(neighborhood_vertex_shader, neighborhood_fragment_shader,
        neighborhood_pipeline_layout, screen.default_render_pass);
}

void SMAAScreenFilter::init() {
    create_samplers();
    create_render_pass();
    load_shaders();
    create_lut_textures();
    create_descriptors();
    create_pipelines();

    // host-visible quad buffer holding swapchain_size * 2 quads:
    //   [0 .. n)   -> offscreen quads (uv 0..1)
    //   [n .. 2n)  -> present quads   (uv = content sub-region)
    vao.size = sizeof(screen_vertices_t) * screen.swapchain_size * 2;
    vao.init_buffer(vk::BufferUsageFlagBits::eVertexBuffer, vkutil::vma_mapped_alloc);

    cached_src_width = 0;
    cached_src_height = 0;
}

void SMAAScreenFilter::ensure_targets(uint32_t width, uint32_t height) {
    if (width == cached_src_width && height == cached_src_height && !edges_images.empty())
        return;

    // frames in flight still use the old targets and descriptor sets,
    // the source size only changes when the game switches resolution so we can afford to wait
    if (!edges_images.empty())
        screen.state.device.waitIdle();

    destroy_targets();

    const uint32_t n = screen.swapchain_size;
    edges_images.resize(n);
    blend_images.resize(n);
    edges_framebuffers.resize(n);
    blend_framebuffers.resize(n);

    vk::Device device = screen.state.device;
    const vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled;

    auto make_fb = [&](vkutil::Image &img) {
        vk::FramebufferCreateInfo fb_info{
            .renderPass = offscreen_render_pass,
            .width = width,
            .height = height,
            .layers = 1,
        };
        fb_info.setAttachments(img.view);
        return device.createFramebuffer(fb_info);
    };

    for (uint32_t i = 0; i < n; i++) {
        edges_images[i].format = vk::Format::eR8G8B8A8Unorm;
        edges_images[i].width = width;
        edges_images[i].height = height;
        edges_images[i].init_image(usage);
        edges_framebuffers[i] = make_fb(edges_images[i]);

        blend_images[i].format = vk::Format::eR8G8B8A8Unorm;
        blend_images[i].width = width;
        blend_images[i].height = height;
        blend_images[i].init_image(usage);
        blend_framebuffers[i] = make_fb(blend_images[i]);
    }

    // write the bindings that only depend on per-image resources:
    //   blend set        -> edges[i], areaTex, searchTex
    //   neighborhood set -> blendTex = blend[i]
    std::vector<vk::DescriptorImageInfo> img_infos;
    std::vector<vk::WriteDescriptorSet> writes;
    img_infos.reserve(n * 4);
    writes.reserve(n * 4);

    auto push_write = [&](vk::DescriptorSet set, uint32_t binding, vk::Sampler sampler, vk::ImageView view) {
        img_infos.push_back(vk::DescriptorImageInfo{
            .sampler = sampler,
            .imageView = view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        });
        vk::WriteDescriptorSet w{
            .dstSet = set,
            .dstBinding = binding,
            .dstArrayElement = 0,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        };
        w.setImageInfo(img_infos.back());
        writes.push_back(w);
    };

    for (uint32_t i = 0; i < n; i++) {
        push_write(blend_sets[i], 0, linear_sampler, edges_images[i].view);
        push_write(blend_sets[i], 1, linear_sampler, area_tex.view);
        push_write(blend_sets[i], 2, point_sampler, search_tex.view);
        push_write(neighborhood_sets[i], 1, linear_sampler, blend_images[i].view);
    }
    // safe because img_infos is reserved up-front and never reallocated, so the
    // pointers stored by setImageInfo stay valid until updateDescriptorSets.
    device.updateDescriptorSets(writes, {});

    cached_src_width = width;
    cached_src_height = height;
}

void SMAAScreenFilter::destroy_targets() {
    vk::Device device = screen.state.device;
    for (auto fb : edges_framebuffers)
        device.destroy(fb);
    for (auto fb : blend_framebuffers)
        device.destroy(fb);
    edges_framebuffers.clear();
    blend_framebuffers.clear();

    for (auto &img : edges_images)
        img.destroy();
    for (auto &img : blend_images)
        img.destroy();
    edges_images.clear();
    blend_images.clear();
}

void SMAAScreenFilter::bind_fullscreen_quad(vk::CommandBuffer cmd, bool sub_region, const Viewport &viewport) {
    // offscreen passes process the whole source in [0,1]; the neighborhood pass
    // narrows to the content sub-region so colorTex and blendTex share one uv.
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    if (sub_region) {
        u0 = viewport.offset_x / static_cast<float>(viewport.texture_width);
        v0 = viewport.offset_y / static_cast<float>(viewport.texture_height);
        u1 = (viewport.offset_x + viewport.width) / static_cast<float>(viewport.texture_width);
        v1 = (viewport.offset_y + viewport.height) / static_cast<float>(viewport.texture_height);
    }

    // triangle strip; if the output is vertically flipped, swap v0/v1.
    screen_vertices_t verts = {
        { { -1.0f, -1.0f, 0.0f }, { u0, v0 } },
        { { 1.0f, -1.0f, 0.0f }, { u1, v0 } },
        { { -1.0f, 1.0f, 0.0f }, { u0, v1 } },
        { { 1.0f, 1.0f, 0.0f }, { u1, v1 } },
    };

    const uint32_t slot = screen.swapchain_image_idx + (sub_region ? screen.swapchain_size : 0);
    const vk::DeviceSize offset = slot * sizeof(screen_vertices_t);
    memcpy(static_cast<uint8_t *>(vao.mapped_data) + offset, verts, sizeof(verts));
    cmd.bindVertexBuffers(0, vao.buffer, offset);
}

void SMAAScreenFilter::render(bool is_pre_renderpass, vk::ImageView src_img, vk::ImageLayout src_layout, const Viewport &viewport) {
    const uint32_t idx = screen.swapchain_image_idx;
    vk::CommandBuffer cmd = screen.current_cmd_buffer;

    const uint32_t src_w = viewport.texture_width;
    const uint32_t src_h = viewport.texture_height;

    SMAAConstant constant{
        .rt_metrics = { 1.0f / src_w, 1.0f / src_h,
            static_cast<float>(src_w), static_cast<float>(src_h) }
    };

    if (is_pre_renderpass) {
        ensure_targets(src_w, src_h);

        // the source color view changes every frame -> bind it into the edge set
        // (binding 0) and the neighborhood set (binding 0).
        std::array<vk::DescriptorImageInfo, 2> src_infos = {
            vk::DescriptorImageInfo{ .sampler = linear_sampler, .imageView = src_img, .imageLayout = src_layout },
            vk::DescriptorImageInfo{ .sampler = linear_sampler, .imageView = src_img, .imageLayout = src_layout },
        };
        std::array<vk::WriteDescriptorSet, 2> src_writes = {
            vk::WriteDescriptorSet{ .dstSet = edge_sets[idx], .dstBinding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler },
            vk::WriteDescriptorSet{ .dstSet = neighborhood_sets[idx], .dstBinding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler },
        };
        src_writes[0].setImageInfo(src_infos[0]);
        src_writes[1].setImageInfo(src_infos[1]);
        screen.state.device.updateDescriptorSets(src_writes, {});

        vk::Viewport vp{ 0.0f, 0.0f, static_cast<float>(src_w), static_cast<float>(src_h), 0.0f, 1.0f };
        vk::Rect2D scissor{ { 0, 0 }, { src_w, src_h } };
        vk::ClearValue clear{ .color = { std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f } } };

        auto run_pass = [&](vk::Framebuffer fb, vk::Pipeline pipeline, vk::PipelineLayout layout,
                            vk::DescriptorSet set) {
            vk::RenderPassBeginInfo begin{
                .renderPass = offscreen_render_pass,
                .framebuffer = fb,
                .renderArea = scissor,
            };
            begin.setClearValues(clear);
            cmd.beginRenderPass(begin, vk::SubpassContents::eInline);
            cmd.setViewport(0, vp);
            cmd.setScissor(0, scissor);
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0, set, {});
            cmd.pushConstants(layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                0, sizeof(SMAAConstant), &constant);
            bind_fullscreen_quad(cmd, /*sub_region=*/false, viewport);
            cmd.draw(screen_vertex_count, 1, 0, 0);
            cmd.endRenderPass();
        };

        // pass 1: edge detection (reads source color)
        run_pass(edges_framebuffers[idx], edge_pipeline, edge_pipeline_layout, edge_sets[idx]);
        // pass 2: blending weight calculation (reads edges + AreaTex + SearchTex)
        run_pass(blend_framebuffers[idx], blend_pipeline, blend_pipeline_layout, blend_sets[idx]);

        // the offscreen render pass leaves them in ShaderReadOnly (= SampledImage)
        edges_images[idx].layout = vkutil::ImageLayout::SampledImage;
        blend_images[idx].layout = vkutil::ImageLayout::SampledImage;
        return;
    }

    // pass 3: neighborhood blending into the (already open) swapchain pass.
    // letterbox viewport, identical math to the single-pass filters.
    vk::Viewport vp{};
    {
        const DisplayRect rect = screen.state.display_rect(screen.frame_aspect, screen.extent.width, screen.extent.height);
        vp.x = rect.x;
        vp.y = rect.y;
        vp.width = rect.w;
        vp.height = rect.h;
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
    }
    vk::Rect2D scissor{ { 0, 0 }, screen.extent };

    cmd.setViewport(0, vp);
    cmd.setScissor(0, scissor);
    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, neighborhood_pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, neighborhood_pipeline_layout, 0,
        neighborhood_sets[idx], {});
    cmd.pushConstants(neighborhood_pipeline_layout,
        vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
        0, sizeof(SMAAConstant), &constant);
    bind_fullscreen_quad(cmd, /*sub_region=*/true, viewport);
    cmd.draw(screen_vertex_count, 1, 0, 0);
}

// ------------FSR 1.0 (FidelityFX Super Resolution) ------------
struct EasuConstant {
    Viewport viewport;
    vk::Extent2D output_size;
};

struct RcasConstant {
    vk::Extent2D offset;
    float sharpening;
};

struct SharpenConstant {
    // the first and the last pixel in the frame
    float limits[4];
    float pixel_step[2];
    vk::Extent2D output_size;
    vk::Extent2D offset;
    float sharpening;
};

FSRScreenFilter::~FSRScreenFilter() {
    vk::Device device = screen.state.device;
    screen.state.wait_device_idle();

    device.destroy(sampler);

    device.destroy(pipeline_easu);
    device.destroy(pipeline_rcas);
    device.destroy(pipeline_sharpen);
    device.destroy(pipeline_layout_easu);
    device.destroy(pipeline_layout_rcas);
    device.destroy(pipeline_layout_sharpen);
    device.destroy(descriptor_pool);
    device.destroy(descriptor_set_layout);

    device.destroy(sharpen_shader);
    device.destroy(rcas_shader);
    device.destroy(easu_shader);
}

void FSRScreenFilter::init() {
    vk::Device device = screen.state.device;

    // create sampler
    vk::SamplerCreateInfo sampler_info{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    };
    sampler = device.createSampler(sampler_info);

    fs::path builtin_shaders_path = screen.state.static_assets / "shaders-builtin/vulkan";

    const bool use_float16 = screen.state.support_float16;
    easu_shader = vkutil::load_shader(device, builtin_shaders_path / (use_float16 ? "fsr_filter_easu.comp.spv" : "fsr_filter_easu_fp32.comp.spv"));
    rcas_shader = vkutil::load_shader(device, builtin_shaders_path / (use_float16 ? "fsr_filter_rcas.comp.spv" : "fsr_filter_rcas_fp32.comp.spv"));
    sharpen_shader = vkutil::load_shader(device, builtin_shaders_path / "fsr_filter_sharpen.comp.spv");

    std::array<vk::DescriptorSetLayoutBinding, 3> layout_bindings = {
        // src img
        vk::DescriptorSetLayoutBinding{
            .binding = 1,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute },
        // dst img
        vk::DescriptorSetLayoutBinding{
            .binding = 2,
            .descriptorType = vk::DescriptorType::eStorageImage,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute },
        // src img sampler
        vk::DescriptorSetLayoutBinding{
            .binding = 3,
            .descriptorType = vk::DescriptorType::eSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .pImmutableSamplers = &sampler },
    };

    vk::DescriptorSetLayoutCreateInfo layout_create_info{};
    layout_create_info.setBindings(layout_bindings);
    descriptor_set_layout = device.createDescriptorSetLayout(layout_create_info);

    std::array<vk::DescriptorPoolSize, 3> pool_sizes{
        vk::DescriptorPoolSize{
            .type = vk::DescriptorType::eSampledImage,
            .descriptorCount = screen.swapchain_size * 3 },
        vk::DescriptorPoolSize{
            .type = vk::DescriptorType::eStorageImage,
            .descriptorCount = screen.swapchain_size * 3 },
        vk::DescriptorPoolSize{
            .type = vk::DescriptorType::eSampler,
            .descriptorCount = screen.swapchain_size * 3 },
    };
    vk::DescriptorPoolCreateInfo pool_info{
        .maxSets = screen.swapchain_size * 3,
    };
    pool_info.setPoolSizes(pool_sizes);
    descriptor_pool = device.createDescriptorPool(pool_info);

    vk::DescriptorSetAllocateInfo descr_set_info{
        .descriptorPool = descriptor_pool,
    };
    std::vector<vk::DescriptorSetLayout> descr_set_layouts(screen.swapchain_size * 3, descriptor_set_layout);
    descr_set_info.setSetLayouts(descr_set_layouts);
    descriptor_sets = device.allocateDescriptorSets(descr_set_info);

    vk::PipelineLayoutCreateInfo layout_info{};
    layout_info.setSetLayouts(descriptor_set_layout);
    vk::PushConstantRange push_constant{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(EasuConstant),
    };
    layout_info.setPushConstantRanges(push_constant);
    pipeline_layout_easu = device.createPipelineLayout(layout_info);

    push_constant.size = sizeof(RcasConstant);
    pipeline_layout_rcas = device.createPipelineLayout(layout_info);

    push_constant.size = sizeof(SharpenConstant);
    pipeline_layout_sharpen = device.createPipelineLayout(layout_info);

    // create the pipelines
    vk::ComputePipelineCreateInfo compute_info{
        .stage = {
            .stage = vk::ShaderStageFlagBits::eCompute,
            .module = easu_shader,
            .pName = "main" },
        .layout = pipeline_layout_easu
    };
    auto result = device.createComputePipeline(nullptr, compute_info);
    if (result.result != vk::Result::eSuccess)
        LOG_ERROR("Failed to create compute pipeline");
    pipeline_easu = result.value;

    compute_info.stage.module = rcas_shader;
    compute_info.layout = pipeline_layout_rcas;
    result = device.createComputePipeline(nullptr, compute_info);
    if (result.result != vk::Result::eSuccess)
        LOG_ERROR("Failed to create compute pipeline");
    pipeline_rcas = result.value;

    compute_info.stage.module = sharpen_shader;
    compute_info.layout = pipeline_layout_sharpen;
    result = device.createComputePipeline(nullptr, compute_info);
    if (result.result != vk::Result::eSuccess)
        LOG_ERROR("Failed to create compute pipeline");
    pipeline_sharpen = result.value;

    // create intermediate images
    intermediate_images.resize(screen.swapchain_size);
    for (auto &img : intermediate_images)
        img.format = vk::Format::eR8G8B8A8Unorm;

    on_resize();
}

void FSRScreenFilter::compute_output_rect() {
    const DisplayRect rect = screen.state.display_rect(output_aspect, screen.extent.width, screen.extent.height);
    output_size.width = std::max(1u, static_cast<uint32_t>(std::round(rect.w)));
    output_size.height = std::max(1u, static_cast<uint32_t>(std::round(rect.h)));
    output_offset.width = static_cast<uint32_t>(std::round((screen.extent.width - output_size.width) / 2.0f));
    output_offset.height = static_cast<uint32_t>(std::round((screen.extent.height - output_size.height) / 2.0f));
}

void FSRScreenFilter::on_resize() {
    compute_output_rect();

    // recreate the intermediate images
    for (auto &img : intermediate_images) {
        img.destroy();
        img.width = output_size.width;
        img.height = output_size.height;
        img.init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled);
    }

    // update the descriptor sets (except the first sampler image as it is not fixed)
    std::vector<vk::DescriptorImageInfo> descr_images(screen.swapchain_size * 3);
    std::vector<vk::WriteDescriptorSet> write_descr(screen.swapchain_size * 3);
    for (size_t i = 0; i < write_descr.size(); i++) {
        descr_images[i].imageView = intermediate_images[i / 3].view;
        write_descr[i].setImageInfo(descr_images[i]);
    }

    if (!screen.swapchain_has_storage) {
        rcas_images.resize(screen.swapchain_size);
        for (auto &img : rcas_images) {
            img.destroy();
            img.width = output_size.width;
            img.height = output_size.height;
            img.format = vk::Format::eR8G8B8A8Unorm;
            img.init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc);
        }
    } else {
        rcas_images.clear();
    }

    for (uint32_t i = 0; i < screen.swapchain_size; i++) {
        // easu dst
        descr_images[i * 3].imageLayout = vk::ImageLayout::eGeneral;
        write_descr[i * 3]
            .setDstSet(descriptor_sets[i * 2])
            .setDstBinding(2)
            .setDescriptorType(vk::DescriptorType::eStorageImage);
        // rcas src
        descr_images[i * 3 + 1].imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        write_descr[i * 3 + 1]
            .setDstSet(descriptor_sets[i * 2 + 1])
            .setDstBinding(1)
            .setDescriptorType(vk::DescriptorType::eSampledImage);
        // rcas dst
        descr_images[i * 3 + 2]
            .setImageView(screen.swapchain_has_storage ? screen.swapchain_views[i] : rcas_images[i].view)
            .setImageLayout(vk::ImageLayout::eGeneral);
        write_descr[i * 3 + 2]
            .setDstSet(descriptor_sets[i * 2 + 1])
            .setDstBinding(2)
            .setDescriptorType(vk::DescriptorType::eStorageImage);
        // sharpen dst
        write_descr.push_back(write_descr[i * 3 + 2]);
        write_descr.back().setDstSet(descriptor_sets[screen.swapchain_size * 2 + i]);
    }
    screen.state.device.updateDescriptorSets(write_descr, {});
}

void FSRScreenFilter::render(bool is_pre_renderpass, vk::ImageView src_img, vk::ImageLayout src_layout, const Viewport &viewport) {
    if (!is_pre_renderpass)
        // we are using compute shaders
        return;

    // the output follows the aspect ratio of the frame, which an app can change at any time
    const float frame_aspect = screen.frame_aspect;
    if (frame_aspect != output_aspect) {
        output_aspect = frame_aspect;
        compute_output_rect();
    }
    vkutil::Image &intermediate = intermediate_images[screen.swapchain_image_idx];
    if (intermediate.width != output_size.width || intermediate.height != output_size.height) {
        // only the image of this swapchain image is resized, the fence of this frame was waited on so it is not in use
        intermediate.destroy();
        intermediate.width = output_size.width;
        intermediate.height = output_size.height;
        intermediate.init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled);

        std::array<vk::DescriptorImageInfo, 2> descr_images{};
        descr_images[0].setImageView(intermediate.view).setImageLayout(vk::ImageLayout::eGeneral);
        descr_images[1].setImageView(intermediate.view).setImageLayout(vk::ImageLayout::eShaderReadOnlyOptimal);
        std::array<vk::WriteDescriptorSet, 2> writes{};
        // easu dst
        writes[0].setDstSet(descriptor_sets[2 * screen.swapchain_image_idx]).setDstBinding(2).setDescriptorType(vk::DescriptorType::eStorageImage).setImageInfo(descr_images[0]);
        // rcas src
        writes[1].setDstSet(descriptor_sets[2 * screen.swapchain_image_idx + 1]).setDstBinding(1).setDescriptorType(vk::DescriptorType::eSampledImage).setImageInfo(descr_images[1]);
        screen.state.device.updateDescriptorSets(writes, {});
    }

    // a frame at least as large as the screen is only sharpened, unless it is so large that the first pass reduces it
    const bool need_first_pass = viewport.width < output_size.width || viewport.height < output_size.height
        || viewport.width > 1.6f * output_size.width || viewport.height > 1.6f * output_size.height;
    const vk::DescriptorSet sharpen_set = descriptor_sets[screen.swapchain_size * 2 + screen.swapchain_image_idx];

    // update descriptor set, (only the src of the first pass)
    vk::DescriptorImageInfo descr_image_info{
        .imageView = src_img,
        .imageLayout = src_layout,
    };
    vk::WriteDescriptorSet write_descr{
        .dstSet = need_first_pass ? descriptor_sets[2 * screen.swapchain_image_idx] : sharpen_set,
        .dstBinding = 1,
        .dstArrayElement = 0,
        .descriptorType = vk::DescriptorType::eSampledImage,
    };
    write_descr.setImageInfo(descr_image_info);
    screen.state.device.updateDescriptorSets(write_descr, {});

    vk::CommandBuffer cmd_buffer = screen.current_cmd_buffer;
    // the game's frame was just rendered
    const vk::MemoryBarrier frame_barrier{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eShaderRead
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eComputeShader, {}, frame_barrier, {}, {});

    const int dispatch_x = (output_size.width + 15) / 16;
    const int dispatch_y = (output_size.height + 15) / 16;
    if (need_first_pass) {
        // first, make a barrier to make sure we can write to the intermediate texture
        // we don't care about the previous content
        intermediate_images[screen.swapchain_image_idx].transition_to_discard(cmd_buffer, vkutil::ImageLayout::StorageImage);

        // upscaling pass, or reducing
        cmd_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline_easu);
        cmd_buffer.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline_layout_easu, 0, descriptor_sets[2 * screen.swapchain_image_idx], {});
        // push the viewport to the shader
        EasuConstant easu_constant{
            .viewport = viewport,
            .output_size = output_size
        };
        cmd_buffer.pushConstants(pipeline_layout_easu, vk::ShaderStageFlagBits::eCompute, 0, sizeof(EasuConstant), &easu_constant);
        cmd_buffer.dispatch(dispatch_x, dispatch_y, 1);
    }

    // meanwhile, we need to clear the swapchain surface
    vk::ImageMemoryBarrier barrier{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = screen.swapchain_images[screen.swapchain_image_idx],
        .subresourceRange = vkutil::color_subresource_range
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eTransfer,
        vk::DependencyFlags(), {}, {}, barrier);

    vk::ClearColorValue clear_color{ std::array<float, 4>({ 0.0f, 0.0f, 0.0f, 0.0f }) };
    cmd_buffer.clearColorImage(screen.swapchain_images[screen.swapchain_image_idx], vk::ImageLayout::eTransferDstOptimal, clear_color, vkutil::color_subresource_range);

    // then transition the read texture to sampled // wait for the previous compute shader to be done
    if (need_first_pass)
        intermediate_images[screen.swapchain_image_idx].transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage);

    if (screen.swapchain_has_storage) {
        // also transition the swapchain image to general
        barrier = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderWrite,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = screen.swapchain_images[screen.swapchain_image_idx],
            .subresourceRange = vkutil::color_subresource_range
        };
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader,
            vk::DependencyFlags(), {}, {}, barrier);
    } else {
        rcas_images[screen.swapchain_image_idx].transition_to_discard(cmd_buffer, vkutil::ImageLayout::StorageImage);
    }

    // sharpening pass
    const RcasConstant rcas_constant{
        .offset = screen.swapchain_has_storage ? output_offset : vk::Extent2D{},
        .sharpening = screen.state.fsr_sharpness.load(std::memory_order_relaxed)
    };
    if (need_first_pass) {
        cmd_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline_rcas);
        cmd_buffer.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline_layout_rcas, 0, descriptor_sets[2 * screen.swapchain_image_idx + 1], {});
        cmd_buffer.pushConstants(pipeline_layout_rcas, vk::ShaderStageFlagBits::eCompute, 0, sizeof(RcasConstant), &rcas_constant);
    } else {
        const float texture_width = static_cast<float>(viewport.texture_width);
        const float texture_height = static_cast<float>(viewport.texture_height);
        const float step_x = static_cast<float>(viewport.width) / static_cast<float>(output_size.width) / texture_width;
        const float step_y = static_cast<float>(viewport.height) / static_cast<float>(output_size.height) / texture_height;
        const SharpenConstant sharpen_constant{
            .limits = { static_cast<float>(viewport.offset_x) / texture_width + 0.5f * step_x,
                static_cast<float>(viewport.offset_y) / texture_height + 0.5f * step_y,
                static_cast<float>(viewport.offset_x + viewport.width) / texture_width - 0.5f * step_x,
                static_cast<float>(viewport.offset_y + viewport.height) / texture_height - 0.5f * step_y },
            .pixel_step = { step_x, step_y },
            .output_size = output_size,
            .offset = rcas_constant.offset,
            .sharpening = rcas_constant.sharpening
        };
        cmd_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline_sharpen);
        cmd_buffer.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline_layout_sharpen, 0, sharpen_set, {});
        cmd_buffer.pushConstants(pipeline_layout_sharpen, vk::ShaderStageFlagBits::eCompute, 0, sizeof(SharpenConstant), &sharpen_constant);
    }
    cmd_buffer.dispatch(dispatch_x, dispatch_y, 1);

    if (!screen.swapchain_has_storage) {
        vkutil::Image &rcas_img = rcas_images[screen.swapchain_image_idx];
        rcas_img.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc);

        const auto off_x = static_cast<int32_t>(output_offset.width);
        const auto off_y = static_cast<int32_t>(output_offset.height);
        const auto out_w = static_cast<int32_t>(output_size.width);
        const auto out_h = static_cast<int32_t>(output_size.height);
        vk::ImageBlit blit_region{
            .srcSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ out_w, out_h, 1 } },
            .dstSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ off_x, off_y, 0 }, vk::Offset3D{ off_x + out_w, off_y + out_h, 1 } }
        };
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
            vk::DependencyFlags(), {}, {}, barrier);
        cmd_buffer.blitImage(rcas_img.image, vk::ImageLayout::eTransferSrcOptimal,
            screen.swapchain_images[screen.swapchain_image_idx], vk::ImageLayout::eTransferDstOptimal,
            blit_region, vk::Filter::eNearest);

        barrier = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = screen.swapchain_images[screen.swapchain_image_idx],
            .subresourceRange = vkutil::color_subresource_range
        };
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eColorAttachmentOutput,
            vk::DependencyFlags(), {}, {}, barrier);
    }

    // the barrier for the render pass will be handled by the renderpass external dependencies
}

} // namespace renderer::vulkan
