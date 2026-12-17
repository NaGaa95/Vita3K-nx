// SPDX-License-Identifier: GPL-3.0-or-later
//
// Open MAKO Spatial Scaler (GPL-3.0-or-later) and SMAA 1x HIGH (MIT) compute
// post-processing for Vulkan. Independent of LSFG and Lossless.dll.

#include <renderer/vulkan/mako_post.h>

#include <renderer/mako_smaa_tables.h>
#include <renderer/vulkan/screen_renderer.h>
#include <renderer/vulkan/state.h>

#include <util/log.h>
#include <vkutil/vkutil.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace renderer::vulkan {
namespace {

struct MakoScalePC {
    int32_t src_offset[2];
    int32_t src_size[2];
    int32_t dst_size[2];
    float sharpness;
    float pad0;
};
static_assert(sizeof(MakoScalePC) == 32);

vk::DescriptorSetLayout create_set_layout(vk::Device device, uint32_t sampled_count) {
    std::vector<vk::DescriptorSetLayoutBinding> bindings;
    bindings.reserve(sampled_count + 1u);
    for (uint32_t i = 0; i < sampled_count; ++i) {
        bindings.push_back(vk::DescriptorSetLayoutBinding{
            .binding = i,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        });
    }
    bindings.push_back(vk::DescriptorSetLayoutBinding{
        .binding = sampled_count,
        .descriptorType = vk::DescriptorType::eStorageImage,
        .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
    });
    vk::DescriptorSetLayoutCreateInfo info{};
    info.setBindings(bindings);
    return device.createDescriptorSetLayout(info);
}

vk::Pipeline create_compute_pipeline(vk::Device device, vk::ShaderModule module, vk::PipelineLayout layout) {
    if (!module)
        return {};
    vk::ComputePipelineCreateInfo info{
        .stage = {
            .stage = vk::ShaderStageFlagBits::eCompute,
            .module = module,
            .pName = "main",
        },
        .layout = layout,
    };
    const auto res = device.createComputePipeline(VK_NULL_HANDLE, info);
    if (res.result != vk::Result::eSuccess)
        return {};
    return res.value;
}

} // namespace

MakoPostProcessor::~MakoPostProcessor() {
    cleanup();
}

bool MakoPostProcessor::ensure_base() {
    if (base_attempted)
        return base_ok;
    base_attempted = true;

    vk::Device device = screen.state.device;
    if (!device)
        return false;

    const auto rgba_features = screen.state.physical_device.getFormatProperties(vk::Format::eR8G8B8A8Unorm).optimalTilingFeatures;
    constexpr auto rw_features = vk::FormatFeatureFlagBits::eStorageImage | vk::FormatFeatureFlagBits::eSampledImage;
    swapchain_can_storage = (rgba_features & rw_features) == rw_features;
    if (!swapchain_can_storage) {
        LOG_WARN("MAKO post-processing: RGBA8 storage/sampled image features are unavailable");
        return false;
    }

    vk::SamplerCreateInfo linear_info{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    };
    linear_sampler = device.createSampler(linear_info);

    vk::SamplerCreateInfo point_info = linear_info;
    point_info.magFilter = vk::Filter::eNearest;
    point_info.minFilter = vk::Filter::eNearest;
    point_sampler = device.createSampler(point_info);

    const fs::path shader_dir = screen.state.static_assets / "shaders-builtin/vulkan";
    scale_shader = vkutil::load_shader(device, shader_dir / "mako_scale.comp.spv");
    smaa_edges_shader = vkutil::load_shader(device, shader_dir / "mako_smaa_edges.comp.spv");
    smaa_weights_shader = vkutil::load_shader(device, shader_dir / "mako_smaa_weights.comp.spv");
    smaa_blend_shader = vkutil::load_shader(device, shader_dir / "mako_smaa_blend.comp.spv");

    if (scale_shader) {
        scale_set_layout = create_set_layout(device, 1);
        vk::PushConstantRange pc{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(MakoScalePC),
        };
        vk::PipelineLayoutCreateInfo pl_info{};
        pl_info.setSetLayouts(scale_set_layout);
        pl_info.setPushConstantRanges(pc);
        scale_pipeline_layout = device.createPipelineLayout(pl_info);
        scale_pipeline = create_compute_pipeline(device, scale_shader, scale_pipeline_layout);
        scale_pipeline_ok = static_cast<bool>(scale_pipeline);
    }
    if (!scale_pipeline_ok)
        LOG_WARN("MAKO Scaler: Vulkan compute shader/pipeline unavailable");

    if (smaa_edges_shader && smaa_weights_shader && smaa_blend_shader) {
        smaa_edges_set_layout = create_set_layout(device, 1);
        smaa_weights_set_layout = create_set_layout(device, 3);
        smaa_blend_set_layout = create_set_layout(device, 2);

        auto make_layout = [&](vk::DescriptorSetLayout set_layout) {
            vk::PipelineLayoutCreateInfo info{};
            info.setSetLayouts(set_layout);
            return device.createPipelineLayout(info);
        };
        smaa_edges_pipeline_layout = make_layout(smaa_edges_set_layout);
        smaa_weights_pipeline_layout = make_layout(smaa_weights_set_layout);
        smaa_blend_pipeline_layout = make_layout(smaa_blend_set_layout);

        smaa_edges_pipeline = create_compute_pipeline(device, smaa_edges_shader, smaa_edges_pipeline_layout);
        smaa_weights_pipeline = create_compute_pipeline(device, smaa_weights_shader, smaa_weights_pipeline_layout);
        smaa_blend_pipeline = create_compute_pipeline(device, smaa_blend_shader, smaa_blend_pipeline_layout);
        smaa_pipelines_ok = static_cast<bool>(smaa_edges_pipeline)
            && static_cast<bool>(smaa_weights_pipeline)
            && static_cast<bool>(smaa_blend_pipeline);
    }
    if (!smaa_pipelines_ok)
        LOG_WARN("MAKO SMAA: Vulkan compute shaders/pipelines unavailable");

    // Prepare SMAA 1x lookup tables expanded to RGBA8; uploaded on the first render command buffer.
    if (smaa_pipelines_ok) {
        auto prep_lut = [](vkutil::Image &img, vkutil::Buffer &staging, uint32_t w, uint32_t h, const std::vector<uint8_t> &rgba) {
            img.format = vk::Format::eR8G8B8A8Unorm;
            img.width = w;
            img.height = h;
            img.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);

            staging.size = rgba.size();
            staging.init_buffer(vk::BufferUsageFlagBits::eTransferSrc, vkutil::vma_mapped_alloc);
            memcpy(staging.mapped_data, rgba.data(), rgba.size());
            if (!staging.is_host_coherent())
                staging.flush(0, rgba.size());
#ifdef __SWITCH__
            else
                armDCacheClean(staging.mapped_data, rgba.size());
#endif
        };

        const uint32_t aw = mako::layer::embedded::smaaAreaTableWidth;
        const uint32_t ah = mako::layer::embedded::smaaAreaTableHeight;
        std::vector<uint8_t> area_rgba(aw * ah * 4u);
        for (uint32_t i = 0; i < aw * ah; ++i) {
            area_rgba[i * 4u + 0u] = mako::layer::embedded::smaaAreaTable[i * 2u + 0u];
            area_rgba[i * 4u + 1u] = mako::layer::embedded::smaaAreaTable[i * 2u + 1u];
            area_rgba[i * 4u + 2u] = 0u;
            area_rgba[i * 4u + 3u] = 255u;
        }
        prep_lut(area_tex, area_staging, aw, ah, area_rgba);

        const uint32_t sw = mako::layer::embedded::smaaSearchTableWidth;
        const uint32_t sh = mako::layer::embedded::smaaSearchTableHeight;
        std::vector<uint8_t> search_rgba(sw * sh * 4u);
        for (uint32_t i = 0; i < sw * sh; ++i) {
            search_rgba[i * 4u + 0u] = mako::layer::embedded::smaaSearchTable[i];
            search_rgba[i * 4u + 1u] = 0u;
            search_rgba[i * 4u + 2u] = 0u;
            search_rgba[i * 4u + 3u] = 255u;
        }
        prep_lut(search_tex, search_staging, sw, sh, search_rgba);
        luts_uploaded = false;
    }

    base_ok = scale_pipeline_ok || smaa_pipelines_ok;
    return base_ok;
}

bool MakoPostProcessor::ensure_swapchain_resources() {
    const uint32_t n = screen.swapchain_size;
    if (n == 0u)
        return false;
    if (swapchain_ready && allocated_swapchain_size == n)
        return true;

    reset_swapchain();

    vk::Device device = screen.state.device;
    const auto sc_features = screen.state.physical_device.getFormatProperties(screen.surface_format.format).optimalTilingFeatures;
    const auto rgba_features = screen.state.physical_device.getFormatProperties(vk::Format::eR8G8B8A8Unorm).optimalTilingFeatures;
    const bool sc_has_dst = static_cast<bool>(screen.surface_capabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eTransferDst)
        && static_cast<bool>(sc_features & vk::FormatFeatureFlagBits::eTransferDst);
    swapchain_can_blit = sc_has_dst
        && static_cast<bool>(rgba_features & vk::FormatFeatureFlagBits::eBlitSrc)
        && static_cast<bool>(sc_features & vk::FormatFeatureFlagBits::eBlitDst);
    swapchain_can_copy = sc_has_dst
        && screen.surface_format.format == vk::Format::eR8G8B8A8Unorm
        && static_cast<bool>(rgba_features & vk::FormatFeatureFlagBits::eTransferSrc);

    const uint32_t sampled_per_frame = (scale_pipeline_ok ? 1u : 0u) + (smaa_pipelines_ok ? 6u : 0u);
    const uint32_t storage_per_frame = (scale_pipeline_ok ? 1u : 0u) + (smaa_pipelines_ok ? 3u : 0u);
    const uint32_t sets_per_frame = (scale_pipeline_ok ? 1u : 0u) + (smaa_pipelines_ok ? 3u : 0u);
    if (sets_per_frame == 0u)
        return false;

    std::array<vk::DescriptorPoolSize, 2> pool_sizes{
        vk::DescriptorPoolSize{ .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = n * sampled_per_frame },
        vk::DescriptorPoolSize{ .type = vk::DescriptorType::eStorageImage, .descriptorCount = n * storage_per_frame },
    };
    vk::DescriptorPoolCreateInfo pool_info{
        .maxSets = n * sets_per_frame,
    };
    pool_info.setPoolSizes(pool_sizes);
    descriptor_pool = device.createDescriptorPool(pool_info);

    auto alloc_sets = [&](vk::DescriptorSetLayout layout) {
        std::vector<vk::DescriptorSetLayout> layouts(n, layout);
        vk::DescriptorSetAllocateInfo info{ .descriptorPool = descriptor_pool };
        info.setSetLayouts(layouts);
        return device.allocateDescriptorSets(info);
    };
    if (scale_pipeline_ok) {
        scale_sets = alloc_sets(scale_set_layout);
        scale_output_images.resize(n);
    }
    if (smaa_pipelines_ok) {
        smaa_edges_sets = alloc_sets(smaa_edges_set_layout);
        smaa_weights_sets = alloc_sets(smaa_weights_set_layout);
        smaa_blend_sets = alloc_sets(smaa_blend_set_layout);
        smaa_edges_images.resize(n);
        smaa_weights_images.resize(n);
        smaa_output_images.resize(n);
    }

    allocated_swapchain_size = n;
    swapchain_ready = true;
    return true;
}

void MakoPostProcessor::ensure_luts_uploaded(vk::CommandBuffer cmd) {
    if (luts_uploaded)
        return;
    auto copy_lut = [&](vkutil::Image &img, const vkutil::Buffer &staging) {
        img.transition_to_discard(cmd, vkutil::ImageLayout::TransferDst);
        vk::BufferImageCopy region{
            .bufferOffset = 0,
            .bufferRowLength = img.width,
            .bufferImageHeight = img.height,
            .imageSubresource = vkutil::color_subresource_layer,
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { img.width, img.height, 1 },
        };
        cmd.copyBufferToImage(staging.buffer, img.image, vk::ImageLayout::eTransferDstOptimal, region);
        img.transition_to(cmd, vkutil::ImageLayout::SampledImage);
    };
    copy_lut(area_tex, area_staging);
    copy_lut(search_tex, search_staging);
    luts_uploaded = true;
}

void MakoPostProcessor::ensure_rw_image(vkutil::Image &img, uint32_t width, uint32_t height, vk::ImageUsageFlags usage) {
    if (img.image && img.width == width && img.height == height)
        return;
    img.destroy();
    img.format = vk::Format::eR8G8B8A8Unorm;
    img.width = width;
    img.height = height;
    img.init_image(usage);
}

bool MakoPostProcessor::apply(bool enable_smaa, bool enable_scaler, float sharpness,
    vk::ImageView &image_view, vk::ImageLayout &layout, Viewport &viewport) {
    if ((!enable_smaa && !enable_scaler) || viewport.texture_width < 16u || viewport.texture_height < 16u
        || viewport.width == 0u || viewport.height == 0u) {
        return false;
    }
    if (!ensure_base() || !ensure_swapchain_resources())
        return false;

    const uint32_t idx = screen.swapchain_image_idx;
    if (idx >= allocated_swapchain_size)
        return false;

    vk::Device device = screen.state.device;
    vk::CommandBuffer cmd = screen.current_cmd_buffer;
    bool synced_input = false;
    auto sync_input_once = [&]() {
        if (synced_input)
            return;
        const vk::MemoryBarrier barrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eComputeShader, {}, barrier, {}, {});
        synced_input = true;
    };

    if (enable_smaa && smaa_pipelines_ok) {
        const uint32_t w = viewport.texture_width;
        const uint32_t h = viewport.texture_height;
        constexpr auto usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
        vkutil::Image &edges = smaa_edges_images[idx];
        vkutil::Image &weights = smaa_weights_images[idx];
        vkutil::Image &out = smaa_output_images[idx];
        ensure_rw_image(edges, w, h, usage);
        ensure_rw_image(weights, w, h, usage);
        ensure_rw_image(out, w, h, usage);

        ensure_luts_uploaded(cmd);
        sync_input_once();

        std::array<vk::DescriptorImageInfo, 9> infos = {
            vk::DescriptorImageInfo{ .sampler = point_sampler, .imageView = image_view, .imageLayout = layout },
            vk::DescriptorImageInfo{ .imageView = edges.view, .imageLayout = vk::ImageLayout::eGeneral },
            vk::DescriptorImageInfo{ .sampler = linear_sampler, .imageView = edges.view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal },
            vk::DescriptorImageInfo{ .sampler = linear_sampler, .imageView = area_tex.view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal },
            vk::DescriptorImageInfo{ .sampler = point_sampler, .imageView = search_tex.view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal },
            vk::DescriptorImageInfo{ .imageView = weights.view, .imageLayout = vk::ImageLayout::eGeneral },
            vk::DescriptorImageInfo{ .sampler = linear_sampler, .imageView = image_view, .imageLayout = layout },
            vk::DescriptorImageInfo{ .sampler = linear_sampler, .imageView = weights.view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal },
            vk::DescriptorImageInfo{ .imageView = out.view, .imageLayout = vk::ImageLayout::eGeneral },
        };
        auto make_write = [](vk::DescriptorSet set, uint32_t binding, vk::DescriptorType type, const vk::DescriptorImageInfo &info) {
            vk::WriteDescriptorSet w{ .dstSet = set, .dstBinding = binding, .descriptorType = type };
            w.setImageInfo(info);
            return w;
        };
        std::array<vk::WriteDescriptorSet, 9> writes = {
            make_write(smaa_edges_sets[idx], 0, vk::DescriptorType::eCombinedImageSampler, infos[0]),
            make_write(smaa_edges_sets[idx], 1, vk::DescriptorType::eStorageImage, infos[1]),
            make_write(smaa_weights_sets[idx], 0, vk::DescriptorType::eCombinedImageSampler, infos[2]),
            make_write(smaa_weights_sets[idx], 1, vk::DescriptorType::eCombinedImageSampler, infos[3]),
            make_write(smaa_weights_sets[idx], 2, vk::DescriptorType::eCombinedImageSampler, infos[4]),
            make_write(smaa_weights_sets[idx], 3, vk::DescriptorType::eStorageImage, infos[5]),
            make_write(smaa_blend_sets[idx], 0, vk::DescriptorType::eCombinedImageSampler, infos[6]),
            make_write(smaa_blend_sets[idx], 1, vk::DescriptorType::eCombinedImageSampler, infos[7]),
            make_write(smaa_blend_sets[idx], 2, vk::DescriptorType::eStorageImage, infos[8]),
        };
        device.updateDescriptorSets(writes, {});

        const uint32_t gx = (w + 7u) / 8u;
        const uint32_t gy = (h + 7u) / 8u;

        edges.transition_to_discard(cmd, vkutil::ImageLayout::StorageImage);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, smaa_edges_pipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, smaa_edges_pipeline_layout, 0, smaa_edges_sets[idx], {});
        cmd.dispatch(gx, gy, 1);

        edges.transition_to(cmd, vkutil::ImageLayout::SampledImage);
        weights.transition_to_discard(cmd, vkutil::ImageLayout::StorageImage);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, smaa_weights_pipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, smaa_weights_pipeline_layout, 0, smaa_weights_sets[idx], {});
        cmd.dispatch(gx, gy, 1);

        weights.transition_to(cmd, vkutil::ImageLayout::SampledImage);
        out.transition_to_discard(cmd, vkutil::ImageLayout::StorageImage);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, smaa_blend_pipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, smaa_blend_pipeline_layout, 0, smaa_blend_sets[idx], {});
        cmd.dispatch(gx, gy, 1);

        out.transition_to(cmd, vkutil::ImageLayout::SampledImage);
        image_view = out.view;
        layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    if (enable_scaler && scale_pipeline_ok && (swapchain_can_blit || swapchain_can_copy)
        && screen.extent.width >= 16u && screen.extent.height >= 16u) {
        const DisplayRect rect = screen.state.display_rect(screen.frame_aspect, screen.extent.width, screen.extent.height);
        const uint32_t out_w = std::clamp(static_cast<uint32_t>(std::lround(rect.w)), 1u, screen.extent.width);
        const uint32_t out_h = std::clamp(static_cast<uint32_t>(std::lround(rect.h)), 1u, screen.extent.height);
        const uint32_t off_x = (screen.extent.width - out_w) / 2u;
        const uint32_t off_y = (screen.extent.height - out_h) / 2u;

        const uint32_t sx = std::min(viewport.offset_x, viewport.texture_width - 1u);
        const uint32_t sy = std::min(viewport.offset_y, viewport.texture_height - 1u);
        const uint32_t sw = std::min(viewport.width, viewport.texture_width - sx);
        const uint32_t sh = std::min(viewport.height, viewport.texture_height - sy);
        if (out_w >= 16u && out_h >= 16u && sw > 0u && sh > 0u) {
            vkutil::Image &scaled = scale_output_images[idx];
            ensure_rw_image(scaled, out_w, out_h, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc);

            sync_input_once();

            std::array<vk::DescriptorImageInfo, 2> infos = {
                vk::DescriptorImageInfo{ .sampler = linear_sampler, .imageView = image_view, .imageLayout = layout },
                vk::DescriptorImageInfo{ .imageView = scaled.view, .imageLayout = vk::ImageLayout::eGeneral },
            };
            std::array<vk::WriteDescriptorSet, 2> writes = {
                vk::WriteDescriptorSet{ .dstSet = scale_sets[idx], .dstBinding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler },
                vk::WriteDescriptorSet{ .dstSet = scale_sets[idx], .dstBinding = 1, .descriptorType = vk::DescriptorType::eStorageImage },
            };
            writes[0].setImageInfo(infos[0]);
            writes[1].setImageInfo(infos[1]);
            device.updateDescriptorSets(writes, {});

            scaled.transition_to_discard(cmd, vkutil::ImageLayout::StorageImage);
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, scale_pipeline);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, scale_pipeline_layout, 0, scale_sets[idx], {});
            const MakoScalePC pc{
                { static_cast<int32_t>(sx), static_cast<int32_t>(sy) },
                { static_cast<int32_t>(sw), static_cast<int32_t>(sh) },
                { static_cast<int32_t>(out_w), static_cast<int32_t>(out_h) },
                std::clamp(sharpness, 0.0f, 1.0f),
                0.0f,
            };
            cmd.pushConstants(scale_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
            cmd.dispatch((out_w + 7u) / 8u, (out_h + 7u) / 8u, 1);

            scaled.transition_to(cmd, vkutil::ImageLayout::TransferSrc);

            const vk::Image swap_img = screen.swapchain_images[idx];
            vk::ImageMemoryBarrier barrier{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swap_img,
                .subresourceRange = vkutil::color_subresource_range,
            };
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eTransfer,
                {}, {}, {}, barrier);

            const vk::ClearColorValue clear_color{ std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 1.0f } };
            cmd.clearColorImage(swap_img, vk::ImageLayout::eTransferDstOptimal, clear_color, vkutil::color_subresource_range);

            barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
            barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                {}, {}, {}, barrier);

            if (swapchain_can_blit) {
                vk::ImageBlit region{
                    .srcSubresource = vkutil::color_subresource_layer,
                    .srcOffsets = std::array<vk::Offset3D, 2>{
                        vk::Offset3D{ 0, 0, 0 },
                        vk::Offset3D{ static_cast<int32_t>(out_w), static_cast<int32_t>(out_h), 1 },
                    },
                    .dstSubresource = vkutil::color_subresource_layer,
                    .dstOffsets = std::array<vk::Offset3D, 2>{
                        vk::Offset3D{ static_cast<int32_t>(off_x), static_cast<int32_t>(off_y), 0 },
                        vk::Offset3D{ static_cast<int32_t>(off_x + out_w), static_cast<int32_t>(off_y + out_h), 1 },
                    },
                };
                cmd.blitImage(scaled.image, vk::ImageLayout::eTransferSrcOptimal,
                    swap_img, vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eNearest);
            } else {
                vk::ImageCopy region{
                    .srcSubresource = vkutil::color_subresource_layer,
                    .srcOffset = { 0, 0, 0 },
                    .dstSubresource = vkutil::color_subresource_layer,
                    .dstOffset = { static_cast<int32_t>(off_x), static_cast<int32_t>(off_y), 0 },
                    .extent = { out_w, out_h, 1 },
                };
                cmd.copyImage(scaled.image, vk::ImageLayout::eTransferSrcOptimal,
                    swap_img, vk::ImageLayout::eTransferDstOptimal, region);
            }

            barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
            barrier.dstAccessMask = vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite;
            barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
            barrier.newLayout = vk::ImageLayout::eGeneral;
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eColorAttachmentOutput,
                {}, {}, {}, barrier);

            return true;
        }
    }

    return false;
}

void MakoPostProcessor::reset_swapchain() {
    vk::Device device = screen.state.device;
    for (auto &img : smaa_edges_images)
        img.destroy();
    for (auto &img : smaa_weights_images)
        img.destroy();
    for (auto &img : smaa_output_images)
        img.destroy();
    for (auto &img : scale_output_images)
        img.destroy();
    smaa_edges_images.clear();
    smaa_weights_images.clear();
    smaa_output_images.clear();
    scale_output_images.clear();

    scale_sets.clear();
    smaa_edges_sets.clear();
    smaa_weights_sets.clear();
    smaa_blend_sets.clear();

    if (descriptor_pool && device) {
        device.destroy(descriptor_pool);
        descriptor_pool = nullptr;
    }
    allocated_swapchain_size = 0;
    swapchain_ready = false;
}

void MakoPostProcessor::cleanup() {
    reset_swapchain();
    area_tex.destroy();
    search_tex.destroy();
    area_staging.destroy();
    search_staging.destroy();
    luts_uploaded = false;

    vk::Device device = screen.state.device;
    if (device) {
        auto destroy_if = [&](auto &handle) {
            if (handle) {
                device.destroy(handle);
                handle = nullptr;
            }
        };
        destroy_if(scale_pipeline);
        destroy_if(smaa_edges_pipeline);
        destroy_if(smaa_weights_pipeline);
        destroy_if(smaa_blend_pipeline);
        destroy_if(scale_pipeline_layout);
        destroy_if(smaa_edges_pipeline_layout);
        destroy_if(smaa_weights_pipeline_layout);
        destroy_if(smaa_blend_pipeline_layout);
        destroy_if(scale_set_layout);
        destroy_if(smaa_edges_set_layout);
        destroy_if(smaa_weights_set_layout);
        destroy_if(smaa_blend_set_layout);
        destroy_if(scale_shader);
        destroy_if(smaa_edges_shader);
        destroy_if(smaa_weights_shader);
        destroy_if(smaa_blend_shader);
        destroy_if(linear_sampler);
        destroy_if(point_sampler);
    }

    scale_pipeline_ok = false;
    smaa_pipelines_ok = false;
    base_attempted = false;
    base_ok = false;
}

} // namespace renderer::vulkan
