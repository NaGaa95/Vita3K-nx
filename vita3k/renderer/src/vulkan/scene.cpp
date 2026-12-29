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

#include <renderer/functions.h>
#include <renderer/vulkan/functions.h>
#include <renderer/vulkan/vertex_input.h>

#include <algorithm>
#include <atomic>
#include <cmath>

#include <gxm/functions.h>
#include <renderer/surface_tracking.h>
#include <renderer/vulkan/gxm_to_vulkan.h>
#ifdef __APPLE__
#include <renderer/vulkan/triangle_fan.h>
#endif

#include <config/state.h>
#include <spdlog/fmt/bin_to_hex.h>

#include <util/log.h>

namespace renderer::vulkan {

#ifdef __SWITCH__
extern std::atomic<uint32_t> g_vk_ordered_draws;
extern std::atomic<uint64_t> g_vk_ordered_primitives;
#endif

static void record_draw_rect(VKContext &context) {
    // The draw can reach past the viewport, in the guard band
    const vk::Rect2D &drawn = context.scissor_set;
    if (drawn.extent.width && drawn.extent.height) {
        context.draw_rect_x0 = std::min(context.draw_rect_x0, drawn.offset.x);
        context.draw_rect_y0 = std::min(context.draw_rect_y0, drawn.offset.y);
        context.draw_rect_x1 = std::max(context.draw_rect_x1, drawn.offset.x + static_cast<int32_t>(drawn.extent.width));
        context.draw_rect_y1 = std::max(context.draw_rect_y1, drawn.offset.y + static_cast<int32_t>(drawn.extent.height));
    }

    const float vx1f = context.viewport.x + context.viewport.width;
    const float vy1f = context.viewport.y + context.viewport.height;
    if (!std::isfinite(context.viewport.x) || !std::isfinite(context.viewport.y)
        || !std::isfinite(vx1f) || !std::isfinite(vy1f))
        return;

    const int32_t sx0 = context.scissor.offset.x;
    const int32_t sy0 = context.scissor.offset.y;
    const int32_t sx1 = sx0 + static_cast<int32_t>(context.scissor.extent.width);
    const int32_t sy1 = sy0 + static_cast<int32_t>(context.scissor.extent.height);
    const int32_t vx0 = static_cast<int32_t>(std::floor(std::min(context.viewport.x, vx1f)));
    const int32_t vy0 = static_cast<int32_t>(std::floor(std::min(context.viewport.y, vy1f)));
    const int32_t vx1 = static_cast<int32_t>(std::ceil(std::max(context.viewport.x, vx1f)));
    const int32_t vy1 = static_cast<int32_t>(std::ceil(std::max(context.viewport.y, vy1f)));
    const int32_t x0 = std::max(sx0, vx0);
    const int32_t y0 = std::max(sy0, vy0);
    const int32_t x1 = std::min(sx1, vx1);
    const int32_t y1 = std::min(sy1, vy1);

    if (x1 <= x0 || y1 <= y0)
        return;

    // surface-sync-max-pixels: only passes drawn into a small viewport or
    // scissor (a luminance or mip chain level) are written back at the scene end.
    const uint32_t max_pixels = context.state.surface_sync_max_pixels.load(std::memory_order_relaxed);
    if (max_pixels && context.state.res_multiplier > 0.0f) {
        const float scale = context.state.res_multiplier * context.state.res_multiplier;
        const double native_pixels = static_cast<double>(x1 - x0) * static_cast<double>(y1 - y0) / scale;
        if (native_pixels <= static_cast<double>(max_pixels)) {
            context.small_draw_x0 = std::min(context.small_draw_x0, x0);
            context.small_draw_y0 = std::min(context.small_draw_y0, y0);
            context.small_draw_x1 = std::max(context.small_draw_x1, x1);
            context.small_draw_y1 = std::max(context.small_draw_y1, y1);
        }
    }
}

#ifdef __SWITCH__
// returns the address and the size of a copy, or no address if the program must read the buffer itself
static std::pair<vk::DeviceAddress, uint32_t> copy_uniform_buffer(VKContext &context, MemState &mem, const ShaderProgram &program, const int block_num, const Address address, const uint32_t declared_size) {
    VKState &state = context.state;
    const uint64_t begin = address;

    if (program.buffer_store) {
        const uint64_t end = begin + declared_size;
        const auto same = std::ranges::find_if(context.stored_ranges, [&](const auto &range) { return begin <= range.second && end >= range.first; });
        if (same == context.stored_ranges.end())
            context.stored_ranges.emplace_back(begin, end);
        else
            *same = { std::min(begin, same->first), std::max(end, same->second) };
        return {};
    }

    const auto mapping = state.mapped_memories.lower_bound(address);
    if (mapping == state.mapped_memories.end() || !std::holds_alternative<vkutil::Buffer>(mapping->second.buffer_impl)
        || mapping->first + static_cast<uint64_t>(mapping->second.size) <= begin)
        return {};
    // the program cannot read past the mapping either
    const uint64_t mapping_end = mapping->first + static_cast<uint64_t>(mapping->second.size);
    const uint32_t size = static_cast<uint32_t>(std::min<uint64_t>(program.uniform_read_sizes.at(block_num), mapping_end - begin));
    const uint64_t end = begin + size;
    constexpr uint32_t max_size = KiB(64);
    if (size == 0 || size > max_size || (address & 3) || !is_valid_addr_range_size(mem, address, size))
        return {};
    if (std::ranges::any_of(context.stored_ranges, [&](const auto &range) { return begin < range.second && end > range.first; }))
        return {};

    VKContext::UniformCopy &last = context.uniform_copies[(address >> 4) % context.uniform_copies.size()];
    const uint64_t hash_generation = state.texture_cache.hash_generation;
    if (last.address == address && last.size >= size && last.scene_timestamp == context.scene_timestamp && last.hash_generation == hash_generation)
        return { last.copy, last.size };

    vkutil::HostRingBuffer &ring = context.uniform_copy_ring_buffer;
    if (!ring.allocate(size, false))
        return {};
    ring.copy(context.prerender_cmd, size, Ptr<const void>(address).get(mem));
    last = { address, size, context.scene_timestamp, hash_generation, context.uniform_copies_address + ring.data_offset };
    return { last.copy, last.size };
}

// fills a block with what the program loads into registers, false if it must read the buffers themselves
static bool fill_register_block(VKContext &context, MemState &mem, const ShaderProgram &program, VKContext::DrawUniforms &uniforms) {
    const shader::RegisterBlockLayout &layout = program.register_block;
    if (layout.size == 0 || program.buffer_store)
        return false;

    VKState &state = context.state;
    std::array<Address, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> addresses{};
    std::array<uint32_t, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> sizes{};
    for (uint32_t i = 0; i < layout.sizes.size(); i++) {
        if (layout.sizes[i] == 0)
            continue;
        if (!(uniforms.set_buffers & (1U << i)) || (uniforms.surface_buffers & (1U << i)))
            return false;

        const uint64_t begin = addresses[i] = uniforms.buffers[i].address;
        const auto mapping = state.mapped_memories.lower_bound(addresses[i]);
        if (mapping == state.mapped_memories.end())
            return false;
        const uint64_t mapping_end = mapping->first + static_cast<uint64_t>(mapping->second.size);
        if (mapping_end <= begin || (begin & 3))
            return false;
        sizes[i] = static_cast<uint32_t>(std::min<uint64_t>(layout.sizes[i], mapping_end - begin));
        if (!is_valid_addr_range_size(mem, addresses[i], sizes[i]))
            return false;
        const uint64_t end = begin + sizes[i];
        if (std::ranges::any_of(context.stored_ranges, [&](const auto &range) { return begin < range.second && end > range.first; }))
            return false;
    }

    const uint64_t hash_generation = state.texture_cache.hash_generation;
    if (uniforms.in_block && !context.info_blocks_stale && uniforms.scene_timestamp == context.scene_timestamp && uniforms.hash_generation == hash_generation
        && uniforms.block_addresses == addresses && uniforms.block_program == program.hash)
        return true;

    vkutil::HostRingBuffer &ring = context.uniform_copy_ring_buffer;
    if (!ring.allocate(layout.size, false))
        return false;
    uint8_t *const block = static_cast<uint8_t *>(ring.mapped_data());
    memset(block, 0, layout.size);
    for (uint32_t i = 0; i < sizes.size(); i++) {
        if (sizes[i])
            memcpy(block + layout.offsets[i], Ptr<const void>(addresses[i]).get(mem), sizes[i]);
    }
    for (const auto &[offset, value] : layout.literals)
        memcpy(block + offset, &value, sizeof(value));
    ring.flush(layout.size);

    uniforms.block_offset = ring.data_offset;
    uniforms.block_program = program.hash;
    uniforms.block_addresses = addresses;
    uniforms.scene_timestamp = context.scene_timestamp;
    uniforms.hash_generation = hash_generation;
    return true;
}
#endif

static void set_uniform_buffer_address(VKContext &context, MemState &mem, const ShaderProgram &program, const bool vertex_shader, const int block_num, const uint32_t size, const Address address, const bool aliases_surface) {
#ifdef __SWITCH__
    const auto [copy, copy_size] = aliases_surface ? std::pair<vk::DeviceAddress, uint32_t>{} : copy_uniform_buffer(context, mem, program, block_num, address, size);
    if (copy) {
        const std::pair<int32_t, int32_t> bounds{ 0, static_cast<int32_t>(copy_size) };
        if (vertex_shader) {
            context.curr_vert_ublock.set_buffer_address(block_num, copy);
            context.curr_vert_ublock.set_buffer_bounds(block_num, bounds);
        } else {
            context.curr_frag_ublock.set_buffer_address(block_num, copy);
            context.curr_frag_ublock.set_buffer_bounds(block_num, bounds);
        }
        return;
    }
#endif
    if (!aliases_surface && context.state.need_cpu_buffer_sync()) {
        // we must always cover everything as some small part of the buffer may get changed only
        context.state.buffer_trapping.access_buffer(address, size, mem, false, true, BufferUse::Uniform);
    }

    const auto [buffer_address, lower_bound, upper_bound] = context.state.get_matching_device_address(address);
    if (vertex_shader) {
        context.curr_vert_ublock.set_buffer_address(block_num, buffer_address);
        context.curr_vert_ublock.set_buffer_bounds(block_num, { lower_bound, upper_bound });
    } else {
        context.curr_frag_ublock.set_buffer_address(block_num, buffer_address);
        context.curr_frag_ublock.set_buffer_bounds(block_num, { lower_bound, upper_bound });
    }
}

#ifdef __SWITCH__
// registers come from the block, only the other reads need the address of a buffer
static void set_draw_uniforms(VKContext &context, MemState &mem, const ShaderProgram &program, const bool vertex_shader) {
    VKContext::DrawUniforms &uniforms = vertex_shader ? context.vertex_uniforms : context.fragment_uniforms;
    const bool in_block = fill_register_block(context, mem, program, uniforms);
    for (uint32_t i = 0; i < uniforms.buffers.size(); i++) {
        const uint32_t bit = 1U << i;
        if ((uniforms.set_buffers & bit) && (!in_block || (program.register_block.addressed_buffers & bit)))
            set_uniform_buffer_address(context, mem, program, vertex_shader, static_cast<int>(i), uniforms.buffers[i].size, uniforms.buffers[i].address, uniforms.surface_buffers & bit);
    }
    uniforms.set_buffers = 0;
    uniforms.surface_buffers = 0;
    // the pipeline is specialized on it
    if (uniforms.in_block != in_block) {
        uniforms.in_block = in_block;
        context.refresh_pipeline = true;
    }
}
#endif

void set_uniform_buffer(VKContext &context, MemState &mem, const ShaderProgram *program, const bool vertex_shader, const int block_num, const int size, Ptr<uint8_t> data) {
    auto offset = program->uniform_buffer_data_offsets.at(block_num);
    if (offset == static_cast<std::uint32_t>(-1)) {
        return;
    }

    const uint32_t data_size_upload = std::min<uint32_t>(size, program->uniform_buffer_sizes.at(block_num) * 4);
    if (context.state.features.enable_memory_mapping) {
        const bool aliases_surface = context.state.surface_cache.sync_surface_for_gpu_read(data.address(), data_size_upload);
        if (!context.state.features.use_register_block) {
            set_uniform_buffer_address(context, mem, *program, vertex_shader, block_num, data_size_upload, data.address(), aliases_surface);
            return;
        }
        VKContext::DrawUniforms &uniforms = vertex_shader ? context.vertex_uniforms : context.fragment_uniforms;
        const uint32_t bit = 1U << block_num;
        uniforms.buffers[block_num] = { data.address(), data_size_upload };
        uniforms.set_buffers |= bit;
        uniforms.surface_buffers = aliases_surface ? uniforms.surface_buffers | bit : uniforms.surface_buffers & ~bit;
    } else {
        const uint32_t offset_start_upload = offset * 4;

        if (vertex_shader) {
            if (!context.vertex_uniform_storage_allocated) {
                // Allocate a region for it. Don't worry though, when the shader program is changed
                context.vertex_uniform_stream_ring_buffer.allocate(program->max_total_uniform_buffer_storage * 4);
                context.vertex_uniform_storage_allocated = true;
            }

            context.vertex_uniform_stream_ring_buffer.copy(context.prerender_cmd, data_size_upload, data.get(mem), offset_start_upload);
        } else {
            if (!context.fragment_uniform_storage_allocated) {
                // Allocate a region for it. Don't worry though, when the shader program is changed
                context.fragment_uniform_stream_ring_buffer.allocate(program->max_total_uniform_buffer_storage * 4);
                context.fragment_uniform_storage_allocated = true;
            }

            context.fragment_uniform_stream_ring_buffer.copy(context.prerender_cmd, data_size_upload, data.get(mem), offset_start_upload);
        }
    }
}

void mid_scene_flush(VKContext &context, const SceGxmNotification notification) {
    // two cases :
    // notification.addr is 0: this means that the mid scene flush must be used as a barrier in the renderpass
    // notification.addr is not 0: this means the app is waiting for this part to be finished to re-use the resources

    // Note: however, when testing, the barrier inside a pipeline does not work (or not entirely, depending on the GPU)
    // maybe because I'm writing using buffer device addresses, not sure...
    // so for the time being always restart the render pass
    // const bool restart_render_pass = notification.address.address() != 0;
    const bool restart_render_pass = true;

    if (restart_render_pass && context.in_renderpass)
        context.stop_render_pass();

    // in case there is no notification, this will happen in the render pass
    vk::MemoryBarrier barrier{
        .srcAccessMask = vk::AccessFlagBits::eShaderWrite,
        .dstAccessMask = vk::AccessFlagBits::eVertexAttributeRead,
    };
    context.render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eVertexShader, vk::PipelineStageFlagBits::eVertexInput,
        vk::DependencyFlags(), barrier, {}, {});

    if (restart_render_pass) {
        // a notification waits for this part of the scene
        context.stop_recording(notification.address.address() != 0);
        context.start_recording();
        context.scene_timestamp++;
    }
}

#ifdef __APPLE__
// restride vertex attribute binding strides to multiple of 4
// needed for metal because it only allows multiples of 4.
void restride_stream(const uint8_t *&stream, uint32_t &size, uint32_t stride) {
    const uint32_t new_stride = align(stride, 4);
    const uint32_t nb_vertex_input = ((size + stride - 1) / stride);

    uint8_t *new_data = new uint8_t[nb_vertex_input * new_stride];
    for (uint32_t i = 0; i < nb_vertex_input; i++) {
        memcpy(new_data + new_stride * i, stream + stride * i, stride);
    }

    stream = new_data;
    size = nb_vertex_input * new_stride;
}
#endif

// when needed, how many descriptor of the given size we allocate for each frame at once
static constexpr uint32_t DESCRIPTOR_PACK_SIZE = 64;

static vk::DescriptorSet retrieve_descriptor(VKContext &context, bool is_vertex, uint16_t textures_count) {
    if (textures_count == 0)
        return context.empty_set;

    VKState &state = context.state;
    FrameDescriptor &frame_descriptor = is_vertex ? state.frame().vert_descriptors[textures_count - 1] : state.frame().frag_descriptors[textures_count - 1];
    if (frame_descriptor.descriptors_idx < frame_descriptor.sets.size())
        return frame_descriptor.sets[frame_descriptor.descriptors_idx++];

    // we have no more frame descriptor available, create a bunch of new one for this specific layout
    vk::DescriptorPoolSize pool_size{
        .type = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = textures_count * DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING
    };

    vk::DescriptorPoolCreateInfo descriptor_pool_info{
        .maxSets = DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING
    };
    descriptor_pool_info.setPoolSizes(pool_size);

    vk::DescriptorPool descriptor_pool = state.device.createDescriptorPool(descriptor_pool_info);
    state.frame_descriptor_pools.push_back(descriptor_pool);

    // allocate all the descriptor sets
    const vk::DescriptorSetLayout set_layout = is_vertex ? state.pipeline_cache.vertex_textures_layout[textures_count] : state.pipeline_cache.fragment_textures_layout[textures_count];
    std::vector<vk::DescriptorSetLayout> layouts(DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING, set_layout);
    vk::DescriptorSetAllocateInfo descr_set_info{
        .descriptorPool = descriptor_pool
    };
    descr_set_info.setSetLayouts(layouts);
    auto descriptor_sets = state.device.allocateDescriptorSets(descr_set_info);

    // distribute them among all frames
    for (int frame_idx = 0; frame_idx < MAX_FRAMES_RENDERING; frame_idx++) {
        FrameObject &frame_object = state.frames[frame_idx];
        FrameDescriptor &frame_descr = is_vertex ? frame_object.vert_descriptors[textures_count - 1] : frame_object.frag_descriptors[textures_count - 1];

        // insert DESCRIPTOR_PACK_SIZE in each frame descriptor
        auto descr_it = descriptor_sets.begin() + frame_idx * DESCRIPTOR_PACK_SIZE;
        frame_descr.sets.insert(frame_descr.sets.end(), descr_it, descr_it + DESCRIPTOR_PACK_SIZE);
    }

    return frame_descriptor.sets[frame_descriptor.descriptors_idx++];
}

static void draw_bind_descriptors(VKContext &context, MemState &mem) {
    VKState &state = context.state;

    std::array<vk::DescriptorSet, 4> descriptors;
    descriptors[0] = context.global_set;
    descriptors[1] = context.rendertarget_set;

    const uint16_t vertex_textures_count = context.record.vertex_program.get(mem)->renderer_data->texture_count;
    const uint16_t fragment_texture_count = context.record.fragment_program.get(mem)->renderer_data->texture_count;

    vk::PipelineLayout pipeline_layout = state.pipeline_cache.pipeline_layouts[vertex_textures_count][fragment_texture_count];

    // try to use last descriptor if it still matches
    bool need_vert_descr = (vertex_textures_count != context.last_vert_texture_count);
    bool need_frag_descr = (fragment_texture_count != context.last_frag_texture_count);

    context.last_vert_texture_count = vertex_textures_count;
    context.last_frag_texture_count = fragment_texture_count;

    {
        if (need_vert_descr) {
            context.last_vert_texture_descriptor = retrieve_descriptor(context, true, vertex_textures_count);
        }
        descriptors[2] = context.last_vert_texture_descriptor;

        if (need_frag_descr) {
            context.last_frag_texture_descriptor = retrieve_descriptor(context, false, fragment_texture_count);
        }
        descriptors[3] = context.last_frag_texture_descriptor;
    }

    // bind textures
    std::array<vk::WriteDescriptorSet, 16> write_descrs;
    // some default sampler in case a slot has never been set and we read a slot with higher idx
    vk::DescriptorImageInfo default_image_info{
        .sampler = context.state.default_image.sampler,
        .imageView = context.state.default_image.view,
        .imageLayout = vk::ImageLayout::eGeneral
    };

    // vertex
    if (need_vert_descr) {
        for (uint32_t i = 0; i < vertex_textures_count; i++) {
            write_descrs[i] = vk::WriteDescriptorSet{
                .dstSet = descriptors[2],
                .dstBinding = i,
                .dstArrayElement = 0,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            };
            write_descrs[i].setImageInfo(context.vertex_textures[i].sampler ? context.vertex_textures[i] : default_image_info);
        }
        state.device.updateDescriptorSets(vertex_textures_count, write_descrs.data(), 0, nullptr);
    }

    // fragment
    if (need_frag_descr) {
        for (uint32_t i = 0; i < fragment_texture_count; i++) {
            write_descrs[i] = vk::WriteDescriptorSet{
                .dstSet = descriptors[3],
                .dstBinding = i,
                .dstArrayElement = 0,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            };
            write_descrs[i].setImageInfo(context.fragment_textures[i].sampler ? context.fragment_textures[i] : default_image_info);
        }
        state.device.updateDescriptorSets(fragment_texture_count, write_descrs.data(), 0, nullptr);
    }

    const bool use_register_block = state.features.use_register_block;
    const uint32_t dynamic_offset_count = state.features.enable_memory_mapping && !use_register_block ? 2U : 4U;
    const uint32_t dynamic_offsets[] = {
        // GXMRenderVertUniformBlock
        context.vertex_info_uniform_buffer.data_offset,
        // GXMRenderFragUniformBlock
        context.fragment_info_uniform_buffer.data_offset,
        // vertex ssbo or registers
        use_register_block ? context.vertex_uniforms.block_offset : context.vertex_uniform_stream_ring_buffer.data_offset,
        // fragment ssbo or registers
        use_register_block ? context.fragment_uniforms.block_offset : context.fragment_uniform_stream_ring_buffer.data_offset
    };

    context.render_cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline_layout, 0,
        descriptors.size(), descriptors.data(), dynamic_offset_count, dynamic_offsets);
}

// vertex count is only used with double buffer mapping
// base_index: smallest index of the draw when its indices were rebased on it (copy path only): per-vertex
// streams then start at that vertex instead of vertex 0.
// Returns false when a stream is too big for its ring: the draw must be skipped, as a cut stream
// would make the vertex fetch read past the buffer.
static bool bind_vertex_streams(VKContext &context, MemState &mem, uint32_t instance_count, uint32_t max_index, uint32_t base_index = 0) {
    GxmRecordState &state = context.record;
    const SceGxmVertexProgram &vertex_program = *state.vertex_program.get(mem);
    VertexProgram *vkvert = vertex_program.renderer_data.get();

    const auto &layout = context.state.pipeline_cache.vertex_input_layout(vertex_program);
    int max_stream_idx = -1;

    for (const SceGxmVertexAttribute &attribute : vertex_program.attributes) {
        if (!vkvert->attribute_infos.contains(attribute.regIndex))
            continue;
        max_stream_idx = std::max<int>(max_stream_idx, attribute.streamIndex);
    }
    max_stream_idx++;

    if (context.state.need_cpu_buffer_sync()) {
        for (int i = 0; i < max_stream_idx; i++)
            state.vertex_streams[i].size = 0;

        for (uint32_t index = 0; index < layout.stream_count; ++index) {
            if (!(layout.used_streams & (1u << index)))
                continue;
            const auto &stream = vertex_program.streams[index];
            const auto last = gxm::is_stream_instancing(SceGxmIndexSource(stream.indexSource)) ? instance_count - 1 : max_index;
            state.vertex_streams[index].size = uint64_t(last) * stream.stride + layout.streams[index].source_record_size;
        }

        for (int i = 0; i < max_stream_idx; i++) {
            if (!(layout.used_streams & (1u << i)) || !state.vertex_streams[i].data)
                continue;
            const Address data = state.vertex_streams[i].data.address();
            const uint32_t size = static_cast<uint32_t>(state.vertex_streams[i].size);
            // handle_draw() only looked at the first vertex
            finish_writes_to(context.state, mem, data, data + size);
            // on the PS Vita, shader stores are used most of the time to write to a vertex buffer
            context.state.buffer_trapping.access_buffer(data, size, mem, context.state.has_shader_store, true, BufferUse::Vertex);
        }
    }

    if (max_stream_idx == 0)
        return true;

    // a ring replaced by a larger buffer (RingBuffer::grow) is destroyed once its work has completed,
    // so no stream may stay bound to it, not even one this draw does not read
    vk::Buffer ring_handle = context.vertex_stream_ring_buffer.handle();
    bool fits = true;
    for (int i = 0; i < max_stream_idx; i++) {
        if ((layout.used_streams & (1u << i)) && state.vertex_streams[i].data) {
            const auto &stream_layout = layout.streams[i];
            const bool unaligned_base = state.vertex_streams[i].data.address() % stream_layout.alignment != 0;
            if (context.state.features.enable_memory_mapping && !stream_layout.repack && !unaligned_base) {
                auto [buffer, offset] = context.state.get_matching_mapping(state.vertex_streams[i].data.cast<void>());
                context.vertex_stream_offsets[i] = offset;
                context.vertex_stream_buffers[i] = buffer;
            } else {
                const auto *stream = state.vertex_streams[i].data.get(mem);
                size_t source_size = state.vertex_streams[i].size;
                const auto &source_layout = vertex_program.streams[i];
                const bool instanced = gxm::is_stream_instancing(SceGxmIndexSource(source_layout.indexSource));
                const size_t records = source_layout.stride == 0 ? 1 : instanced ? instance_count : size_t(max_index) + 1;
                if (stream_layout.repack || stream_layout.extended_source) {
                    source_size = std::max<uint64_t>(source_size, (records - 1) * uint64_t(source_layout.stride) + stream_layout.source_record_size);
                    if (source_size > context.vertex_stream_ring_buffer.max_request()
                        || !is_valid_addr_range_size(mem, state.vertex_streams[i].data.address(), source_size))
                        throw std::runtime_error("Invalid Vulkan vertex stream span");
                } else if (base_index != 0 && !instanced) {
                    // the indices were rebased on base_index, the stream starts at that vertex
                    const size_t skip = std::min<uint64_t>(uint64_t(base_index) * source_layout.stride, source_size);
                    stream += skip;
                    source_size -= skip;
                }
                if (!context.vertex_stream_ring_buffer.handle())
                    context.vertex_stream_ring_buffer.create();
                if (stream_layout.repack) {
                    const uint64_t size = (records - 1) * uint64_t(stream_layout.stride) + stream_layout.record_size;
                    if (size > context.vertex_stream_ring_buffer.max_request())
                        throw std::runtime_error("Repacked vertex stream exceeds buffer limits");
                    if (context.vertex_stream_ring_buffer.allocate(uint32_t(size), false)) {
                        repack_vertex_stream(stream_layout, source_layout.stride, stream, source_size,
                            static_cast<uint8_t *>(context.vertex_stream_ring_buffer.mapped_data()), records);
                        context.vertex_stream_ring_buffer.flush(uint32_t(size));
                    } else {
                        LOG_ERROR("The vertex ring is full of work not submitted yet, skipping the draw");
                        fits = false;
                    }
                } else if (source_size > context.vertex_stream_ring_buffer.max_request()) {
                    LOG_ERROR("Vertex stream {} of {} bytes does not fit in the vertex ring, skipping the draw", i, source_size);
                    fits = false;
                } else if (!context.vertex_stream_ring_buffer.allocate(context.prerender_cmd, uint32_t(source_size), stream, false)) {
                    LOG_ERROR("The vertex ring is full of work not submitted yet, skipping the draw");
                    fits = false;
                }
                const vk::Buffer new_ring_handle = context.vertex_stream_ring_buffer.handle();
                if (ring_handle && new_ring_handle != ring_handle)
                    std::replace(std::begin(context.vertex_stream_buffers), std::end(context.vertex_stream_buffers), ring_handle, new_ring_handle);
                ring_handle = new_ring_handle;
                context.vertex_stream_offsets[i] = context.vertex_stream_ring_buffer.data_offset;
                context.vertex_stream_buffers[i] = new_ring_handle;
            }

            state.vertex_streams[i].data = nullptr;
            state.vertex_streams[i].size = 0;
        }
    }

    if (!fits)
        return false;

    if (!layout.attribute_bindings) {
        context.render_cmd.bindVertexBuffers(0, max_stream_idx, context.vertex_stream_buffers, context.vertex_stream_offsets);
        return true;
    }

    static thread_local std::vector<vk::Buffer> buffers;
    static thread_local std::vector<vk::DeviceSize> offsets;
    buffers.clear();
    offsets.clear();
    for (size_t i = 0; i < vertex_program.attributes.size(); ++i) {
        const auto &attribute = vertex_program.attributes[i];
        if (!vkvert->attribute_infos.contains(attribute.regIndex))
            continue;
        buffers.push_back(context.vertex_stream_buffers[attribute.streamIndex]);
        offsets.push_back(context.vertex_stream_offsets[attribute.streamIndex] + layout.attribute_offsets[i]);
    }
    context.render_cmd.bindVertexBuffers(0, buffers, offsets);
    return true;
}

struct OrderedMaskIndices {
    vk::Buffer buffer;
    uint32_t offset;
    uint32_t count;
};

static OrderedMaskIndices prepare_ordered_mask_indices(VKContext &context, SceGxmPrimitiveType type,
    SceGxmIndexFormat format, Ptr<void> indices, size_t count, MemState &mem) {
    const size_t primitive_count = count > 2 ? count - 2 : 0;
    const uint32_t index_size = format == SCE_GXM_INDEX_FORMAT_U16 ? 2 : 4;
    if (primitive_count > std::numeric_limits<uint32_t>::max() / (3 * index_size)) {
        LOG_ERROR("Masked framebuffer fetch index expansion is too large: {} indices", count);
        throw std::runtime_error("Masked framebuffer fetch index expansion exceeds buffer limits");
    }
    const uint32_t output_count = static_cast<uint32_t>(primitive_count * 3);
    if (!output_count)
        return { nullptr, 0, 0 };

    std::vector<vk::BufferCopy> copies;
    copies.reserve(output_count);
    for (size_t primitive = 0; primitive < primitive_count; ++primitive) {
        // Keep the first (provoking) vertex while correcting alternating strip winding.
        const std::array<size_t, 3> vertices = type == SCE_GXM_PRIMITIVE_TRIANGLE_FAN
            ? std::array<size_t, 3>{ 0, primitive + 1, primitive + 2 }
            : std::array<size_t, 3>{ primitive, primitive + 1 + (primitive & 1), primitive + 2 - (primitive & 1) };
        for (const auto vertex : vertices)
            copies.push_back({ vertex * index_size, copies.size() * index_size, index_size });
    }

    if (!context.state.features.enable_memory_mapping) {
        const auto *source = indices.cast<uint8_t>().get(mem);
        vkutil::Buffer expanded(output_count * index_size);
        expanded.init_buffer(vk::BufferUsageFlagBits::eIndexBuffer, vkutil::vma_mapped_alloc);
        auto *destination = static_cast<uint8_t *>(expanded.mapped_data);
        for (const auto &copy : copies)
            memcpy(destination + copy.dstOffset, source + copy.srcOffset, index_size);
        context.state.allocator.flushAllocation(expanded.allocation, 0, VK_WHOLE_SIZE);
        const auto buffer = expanded.buffer;
        context.state.frame().destroy_queue.add_buffer(expanded);
        return { buffer, 0, output_count };
    }

    if (context.state.mapping_method == MappingMethod::DoubleBuffer)
        context.state.buffer_trapping.access_buffer(indices.address(), count * index_size, mem);
    const auto [source, source_offset] = context.state.get_matching_mapping(indices);
    for (auto &copy : copies)
        copy.srcOffset += source_offset;

    if (context.in_renderpass)
        context.stop_render_pass();
    const vk::MemoryBarrier source_barrier{
        .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead
    };
    context.render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer,
        {}, source_barrier, {}, {});
    vkutil::Buffer expanded(output_count * index_size);
    expanded.init_buffer(vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eIndexBuffer);
    context.render_cmd.copyBuffer(source, expanded.buffer, copies);
    const vk::MemoryBarrier index_barrier{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eIndexRead
    };
    context.render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eVertexInput,
        {}, index_barrier, {}, {});
    const auto buffer = expanded.buffer;
    context.state.frame().destroy_queue.add_buffer(expanded);
    return { buffer, 0, output_count };
}

static void framebuffer_fetch_barrier(VKContext &context) {
    const vk::MemoryBarrier barrier{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eInputAttachmentRead
    };
    context.render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eFragmentShader,
        vk::DependencyFlagBits::eByRegion, barrier, {}, {});
}

void draw(VKContext &context, SceGxmPrimitiveType type, SceGxmIndexFormat format,
    Ptr<void> indices, size_t count, uint32_t instance_count, MemState &mem, const Config &config, int32_t base_vertex) {
    // Without a mask attachment, mask updates would overwrite the color surface.
    if (!context.state.features.use_mask_bit && context.record.fragment_program.get(mem)->is_maskupdate)
        return;
    const SceGxmFragmentProgram &gxm_fragment_program = *context.record.fragment_program.get(mem);

    void *indices_ptr = indices.get(mem);

    context.check_for_macroblock_change(true);

    const bool maskupdate = gxm_fragment_program.is_maskupdate;
    const SceGxmProgram &fragment_program_gxp = *gxm_fragment_program.program.get(mem);
    const bool uses_framebuffer_fetch = !maskupdate && fragment_program_gxp.is_frag_color_used()
        && context.record.front_side_fragment_program_mode != SCE_GXM_FRAGMENT_PROGRAM_DISABLED && !fragment_program_gxp.has_no_effect();
    const bool masked_fetch = uses_framebuffer_fetch && context.state.features.should_use_shader_interlock()
        && context.state.features.use_mask_bit && context.render_target->mask_may_reject;
    const bool ordered_fetch = masked_fetch && !context.state.support_rasterized_order_access;
    if (context.shader_hints.masked_framebuffer_fetch != masked_fetch) {
        context.shader_hints.masked_framebuffer_fetch = masked_fetch;
        context.refresh_pipeline = true;
    }
    std::optional<OrderedMaskIndices> ordered_indices;
    if (ordered_fetch && (type == SCE_GXM_PRIMITIVE_TRIANGLE_STRIP || type == SCE_GXM_PRIMITIVE_TRIANGLE_FAN)) {
        ordered_indices = prepare_ordered_mask_indices(context, type, format, indices, count, mem);
        type = SCE_GXM_PRIMITIVE_TRIANGLES;
    }
#ifdef __APPLE__
    // Metal has no native triangle-fan support. MoltenVK supports it through portability extensions but their
    // implementation does it via a GPU index-expansion that ends the current render pass on every fan draw.
    // On games that frequently use triangle fans (ex. Disgaea 3), this is very costly.
    // Thus, we will expand the fan to triangles ourselves (on CPU) and give MVK a plain triangle list
    // If other GPUs end up having this problem (unlikely but mali/adreno?) then it should be a FeatureState var instead of an ifdef
    const size_t fan_index_size = (format == SCE_GXM_INDEX_FORMAT_U16) ? 2 : 4;
    const bool is_fan = ((type == SCE_GXM_PRIMITIVE_TRIANGLE_FAN) && (count >= 3));
    // expanded list should fit into the 64mb index ring buffer and oversized fans fall back to MVK's method
    const bool expand_fan_for_metal = is_fan && (count - 2) <= MiB(64) / (3 * fan_index_size);
    if (expand_fan_for_metal)
        type = SCE_GXM_PRIMITIVE_TRIANGLES;
#endif
    if (masked_fetch)
        LOG_INFO_ONCE("Using late-tested framebuffer fetch for rejecting GXM masks; programmable blending is ordered per primitive when rasterization-order attachment access is unavailable");

    // the mask is only read by the draws while it can reject pixels, and written by the mask updates
    if (context.state.features.use_mask_bit && context.render_target->mask_clear_pending && (maskupdate || context.render_target->mask_may_reject)) {
        if (context.in_renderpass)
            context.stop_render_pass();
        context.render_target->ensure_mask();
        context.clear_mask();
    }

    if (context.in_renderpass && context.in_maskupdate_pass != maskupdate)
        context.stop_render_pass();

    if (!context.in_renderpass)
        context.start_render_pass(true, maskupdate);

    // a draw whose color nothing observes and which leaves depth, stencil and guest memory untouched has no effect,
    // unless it counts samples for a visibility query (the render pass is started above so the scene still clears)
    if (context.record.skip_color_output && !may_write_depth_stencil(context.record) && !may_store_to_memory(context.record, mem)
        && !(context.current_visibility_buffer != nullptr && context.current_query_idx != -1)) {
        for (auto &stream : context.record.vertex_streams) {
            stream.data = nullptr;
            stream.size = 0;
        }
        context.vertex_uniform_storage_allocated = false;
        context.fragment_uniform_storage_allocated = false;
        context.vertex_uniforms.set_buffers = 0;
        context.fragment_uniforms.set_buffers = 0;
        return;
    }

    // when we do multiple render pass for one scene (shader interlock or slow macroblock),
    // we need to always load the depth-stencil after the first draw
    // (restarted passes must also load it unless they enter a fresh macroblock)
    if (!maskupdate && context.is_first_scene_draw
        && (context.state.features.support_shader_interlock || context.state.features.use_mask_bit
            || context.ignore_macroblock || !context.render_target->has_macroblock_sync)) {
        // update the render pass to load and store the depth and stencil
        context.current_render_pass = context.state.pipeline_cache.retrieve_render_pass(context.current_color_format, true, true, true, !context.record.color_surface.data, false,
            context.state.surface_cache.color_surface_has_raw_alias(context.record.color_surface.data.address()));
        context.is_first_scene_draw = false;
    }

    if (context.state.features.preserve_f16_nan_as_u16) {
        const VKFragmentProgram &vk_frag_program = *reinterpret_cast<VKFragmentProgram *>(gxm_fragment_program.renderer_data.get());
        if (vk_frag_program.blending.blendEnable)
            context.state.surface_cache.mark_current_surface_blended();
    }

    const bool uses_interlock = uses_framebuffer_fetch && context.state.features.support_shader_interlock && !masked_fetch;
    if (!maskupdate && context.state.features.support_shader_interlock
        && uses_interlock != context.last_draw_was_framebuffer_fetch) {
        // restart the render pass to act as a barrier
        context.end_visibility_query();
        context.render_cmd.endRenderPass();
        // the interlock writes of the shader and the attachment accesses of the other kind of pass are not ordered by the render pass dependencies
        const vk::MemoryBarrier pass_barrier{
            .srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eDepthStencilAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite
                | vk::AccessFlagBits::eInputAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentWrite
        };
        const auto fragment_stages = vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader
            | vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests;
        context.render_cmd.pipelineBarrier(fragment_stages, fragment_stages, vk::DependencyFlags(), pass_barrier, {}, {});

        if (uses_interlock) {
            context.curr_renderpass_info.framebuffer = context.current_shader_interlock_framebuffer;
            context.curr_renderpass_info.renderPass = context.current_shader_interlock_pass;
        } else {
            context.curr_renderpass_info.framebuffer = context.current_framebuffer;
            context.curr_renderpass_info.renderPass = context.current_render_pass;
        }

        context.render_cmd.beginRenderPass(context.curr_renderpass_info, vk::SubpassContents::eInline);
        context.last_draw_was_framebuffer_fetch = uses_interlock;
    }
    // nothing can observe the color when the previous draws did not write any
    if (uses_framebuffer_fetch && (masked_fetch || (context.state.features.direct_fragcolor && !context.record.skip_color_output)))
        framebuffer_fetch_barrier(context);

    if (!maskupdate && context.current_visibility_buffer != nullptr && context.current_query_idx != -1 && !context.is_in_query) {
        context.begin_visibility_query();
    }

    const auto depth_format = context.record.depth_stencil_surface.get_format();
    const bool float_depth = gxm::is_float_depth_format(depth_format);
    const bool unclamped_depth = !maskupdate && context.record.viewport_flat && float_depth
        && context.state.support_unclamped_depth
        && context.state.deep_stencil_use == vk::Format::eD32SfloatS8Uint;
    if (context.record.unclamped_depth != unclamped_depth) {
        context.record.unclamped_depth = unclamped_depth;
        context.refresh_pipeline = true;
    }

#ifdef __SWITCH__
    if (context.state.features.use_register_block) {
        set_draw_uniforms(context, mem, *context.record.vertex_program.get(mem)->renderer_data, true);
        set_draw_uniforms(context, mem, *gxm_fragment_program.renderer_data, false);
    }
#endif

    // do we need to check for a pipeline change?
    if (context.refresh_pipeline || type != context.last_primitive || context.current_pipeline == nullptr) {
        context.refresh_pipeline = false;
        context.last_primitive = type;

        // We don't want to defer cases where we draw a whole quad over the screen as these draws could be necessary
        // to be able to see anything
        bool can_be_whole_quad = instance_count == 1 && count <= 6;
#ifdef __SWITCH__
        // Compiling a pipeline on the render thread stalls frame production and
        // preempts a guest core for the whole NAK compile. Let the async workers
        // take even the whole-screen quads; the draw skips until it is ready.
        can_be_whole_quad = false;
#endif
        vk::Pipeline new_pipeline = context.state.pipeline_cache.retrieve_pipeline(context, type, !can_be_whole_quad, mem);

        if (new_pipeline != context.current_pipeline) {
            context.current_pipeline = new_pipeline;

            if (new_pipeline != nullptr) {
                context.render_cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, context.current_pipeline);
                if (context.state.support_native_unaligned_vertex_input) {
                    const auto &layout = context.state.pipeline_cache.vertex_input_layout(*context.record.vertex_program.get(mem));
                    context.render_cmd.setVertexInputEXT(layout.dynamic_bindings, layout.dynamic_attributes);
                }
            }
        }
    }

    // can happen with asynchronous pipeline compilation
    if (context.current_pipeline == nullptr)
        return;

    if (config.log_active_shaders) {
        const std::string hash_text_f = hex_string(context.record.fragment_program_hash);
        const std::string hash_text_v = hex_string(context.record.vertex_program_hash);

        LOG_DEBUG("\nVertex  : {}\nFragment: {}", hash_text_v, hash_text_f);
        LOG_DEBUG("Vertex default uniform buffer: {}\n", spdlog::to_hex(context.ubo_data[0], 16));
        LOG_DEBUG("Fragment default uniform buffer: {}\n", spdlog::to_hex(context.ubo_data[SCE_GXM_REAL_MAX_UNIFORM_BUFFER], 16));
    }

    const bool use_memory_mapping = context.state.features.enable_memory_mapping;

    // update uniforms if needed
    // first update the buffer and texture count
    auto &vert_render_data = context.record.vertex_program.get(mem)->renderer_data;
    auto &frag_render_data = context.record.fragment_program.get(mem)->renderer_data;

    if (use_memory_mapping) {
        context.curr_vert_ublock.set_buffer_count(vert_render_data->buffer_count);
        context.curr_frag_ublock.set_buffer_count(frag_render_data->buffer_count);
    }

    if (context.state.features.use_texture_viewport) {
        context.curr_vert_ublock.set_texture_count(vert_render_data->texture_count);
        context.curr_frag_ublock.set_texture_count(frag_render_data->texture_count);
    }

    const bool has_msaa = context.render_target->multisample_mode;
    const bool has_downscale = context.record.color_surface.downscale;
    float pixel_scale = context.state.res_multiplier;
    if (has_msaa && !has_downscale)
        pixel_scale *= 2;
    else if (!has_msaa && has_downscale)
        pixel_scale /= 2;

    auto &vert_ublock = context.curr_vert_ublock.base_block;
    // The surface is twice as large with MSAA and no downscale. The guest viewport is not halved for a surface of half
    // the size of the render target (surface_downscale).
    const float units_per_pixel = (has_msaa && !has_downscale) ? 2.0f : 1.0f;
    const float viewport_scale = context.state.res_multiplier * context.surface_downscale;
    vert_ublock.screen_width = context.render_target->width / context.state.res_multiplier;
    vert_ublock.screen_height = context.render_target->height / context.state.res_multiplier;
    // the viewport of Vulkan flips: the shader only shrinks to it, as it is larger by the guard band, and mirrors
    const vk::PhysicalDeviceLimits &limits = context.state.physical_device_properties.limits;
    const renderer::HostViewportLimits viewport_limits{
        .max_size = { static_cast<float>(limits.maxViewportDimensions[0]), static_cast<float>(limits.maxViewportDimensions[1]) },
        .bounds = { limits.viewportBoundsRange[0], limits.viewportBoundsRange[1] }
    };
    const float guard_band = renderer::get_host_guard_band(context.record, units_per_pixel, viewport_scale, vert_ublock.screen_width / context.surface_downscale, vert_ublock.screen_height / context.surface_downscale, viewport_limits);
    vert_ublock.viewport_flip = { (context.record.viewport_flat ? 1.0f : context.record.viewport_flip[0]) / guard_band, 1.0f / guard_band, 1.0f, 1.0f };
    vert_ublock.viewport_flag = (context.record.viewport_flat) ? 0.0f : 1.0f;
    vert_ublock.z_offset = context.record.z_offset;
    vert_ublock.z_scale = context.record.z_scale;
    vert_ublock.point_scale = pixel_scale;
    vert_ublock.far_clip = !context.record.unclamped_depth && draw_drops_fragments_beyond_far_plane(context.record) ? 1.0f : 0.0f;
    // in the units of screen_width
    vert_ublock.viewport_x_offset = context.record.viewport_xy[0] * context.surface_downscale;
    vert_ublock.viewport_y_offset = context.record.viewport_xy[1] * context.surface_downscale;
    vert_ublock.viewport_x_scale = context.record.viewport_xy[2] * context.surface_downscale;
    vert_ublock.viewport_y_scale = context.record.viewport_xy[3] * context.surface_downscale;
    vert_ublock.units_per_pixel = units_per_pixel * context.surface_downscale;
    // without large points the size of a point has to be 1
    const float corner_size = context.state.physical_device_features.largePoints ? static_cast<float>(context.record.line_width) * viewport_scale : 1.0f;
    // the polygon mode is only for triangles
    const bool draws_corners = context.record.front_polygon_mode == SCE_GXM_POLYGON_MODE_TRIANGLE_POINT && type != SCE_GXM_PRIMITIVE_LINES && type != SCE_GXM_PRIMITIVE_POINTS;
    vert_ublock.corner_size = draws_corners ? corner_size : 0.0f;
    vert_ublock.unclamped_depth = context.record.unclamped_depth ? 1.0f : 0.0f;

    if (context.info_blocks_stale || context.curr_vert_ublock.changed || memcmp(&context.prev_vert_ublock, &vert_ublock, sizeof(vert_ublock)) != 0) {
        // TODO: this intermediate step can be avoided
        context.curr_vert_ublock.copy_to(context.shader_info_temp);
        context.vertex_info_uniform_buffer.allocate(context.prerender_cmd, context.curr_vert_ublock.get_size(), context.shader_info_temp);
        memcpy(&context.prev_vert_ublock, &vert_ublock, sizeof(vert_ublock));
    }

    auto &frag_ublock = context.curr_frag_ublock.base_block;
    frag_ublock.writing_mask = context.record.writing_mask;
    frag_ublock.iterator_written_mask = static_cast<float>(vert_render_data->varying_location_mask);
    frag_ublock.use_raw_image = context.state.features.preserve_f16_nan_as_u16
            && context.record.color_base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16
            && context.state.surface_cache.current_surface_raw_is_valid()
        ? 1.0f
        : 0.0f;
    frag_ublock.res_multiplier = pixel_scale;
    frag_ublock.surface_lod = std::log2(context.state.res_multiplier);

    frag_ublock.cast_sampler_mask = static_cast<float>(context.curr_frag_ublock.cast_sampler_bits);
    frag_ublock.cast_phase_mask = static_cast<float>(context.curr_frag_ublock.cast_phase_bits);
    frag_ublock.raw_cast_mask = static_cast<float>(context.curr_frag_ublock.raw_cast_bits);
    frag_ublock.inv_frag_width = 1.0f / static_cast<float>(context.render_target->width);
    frag_ublock.inv_frag_height = 1.0f / static_cast<float>(context.render_target->height);
    // Cast dimensions exclude the render target MSAA and downscale factors.
    frag_ublock.surface_res_multiplier = context.state.res_multiplier;

    if (context.info_blocks_stale || context.curr_frag_ublock.changed || memcmp(&context.prev_frag_ublock, &frag_ublock, sizeof(frag_ublock)) != 0) {
        // TODO: this intermediate step can be avoided
        context.curr_frag_ublock.copy_to(context.shader_info_temp);
        context.fragment_info_uniform_buffer.allocate(context.prerender_cmd, context.curr_frag_ublock.get_size(), context.shader_info_temp);
        memcpy(&context.prev_frag_ublock, &frag_ublock, sizeof(frag_ublock));
    }

    context.info_blocks_stale = false;

    // create, update and bind descriptors (uniforms and textures)
    draw_bind_descriptors(context, mem);

    // Upload index data.
    vk::IndexType index_type = (format == SCE_GXM_INDEX_FORMAT_U16) ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const size_t index_size = (format == SCE_GXM_INDEX_FORMAT_U16) ? 2 : 4;

    uint32_t max_index = 0;
    // first vertex copied by the copy path, the indices are rebased on it
    uint32_t min_index = 0;
    // false when the indices or a vertex stream are too big for their ring, the draw is then skipped
    bool draw_fits = true;
    const auto &input_layout = context.state.pipeline_cache.vertex_input_layout(*context.record.vertex_program.get(mem));
    if (use_memory_mapping) {
#ifdef __APPLE__
        // macOS does not yet have memory mapping but it will soon
        // The memory mapping + expansion combo is not wired up because it relies on index_stream_ring_buffer
        // which is explicitly unavailable under memory mapping, so it will need restructuring when that comes
        assert(!expand_fan_for_metal);
#endif
        auto [buffer, offset] = context.state.get_matching_mapping(indices);
        if (context.state.need_cpu_buffer_sync()) {
            TrappedBuffer *trapped_buffer = context.state.buffer_trapping.access_buffer(indices.address(), count * index_size, mem);
            if (trapped_buffer->extra == ~0) {
                // store the max element in extra
                if (format == SCE_GXM_INDEX_FORMAT_U16) {
                    uint16_t *data = indices.cast<uint16_t>().get(mem);
                    trapped_buffer->extra = *std::max_element(&data[0], &data[count]);
                } else {
                    uint32_t *data = indices.cast<uint32_t>().get(mem);
                    trapped_buffer->extra = *std::max_element(&data[0], &data[count]);
                }
            }
            // the vertices are fetched at index + base_vertex
            max_index = trapped_buffer->extra + static_cast<uint32_t>(std::max(base_vertex, 0));
        }
        context.render_cmd.bindIndexBuffer(buffer, offset, index_type);
    } else if (!ordered_indices) {
#ifdef __APPLE__
        // Expand a triangle fan into a triangle list and stream that instead
        std::vector<uint16_t> fan_indices_u16;
        std::vector<uint32_t> fan_indices_u32;
        if (expand_fan_for_metal) {
            if (format == SCE_GXM_INDEX_FORMAT_U16) {
                fan_indices_u16 = triangle_fan_to_list(static_cast<const uint16_t *>(indices_ptr), count);
                indices_ptr = fan_indices_u16.data();
                count = fan_indices_u16.size();
            } else {
                fan_indices_u32 = triangle_fan_to_list(static_cast<const uint32_t *>(indices_ptr), count);
                indices_ptr = fan_indices_u32.data();
                count = fan_indices_u32.size();
            }
        }
#endif
        if (count && index_size * count > context.index_stream_ring_buffer.max_request()) {
            LOG_ERROR("{} indices do not fit in the index ring, skipping the draw", count);
            draw_fits = false;
        }
        if (count && draw_fits) {
            const size_t index_buffer_size = index_size * count;
            // Copy only the vertex range the draw uses: rebase the indices on the smallest one, so the vertex
            // streams are copied from that vertex instead of vertex 0. A draw using a few vertices at the end of a
            // large buffer otherwise copies the whole buffer, and the ring wraps over data not yet consumed.
            // The shader reads the original index when it uses the INDEX semantic, so the indices are left as they are then.
            // Repacked and extended streams are always read from vertex 0.
            const bool index_used = context.record.vertex_program.get(mem)->program.get(mem)->program_flags & SCE_GXM_PROGRAM_FLAG_INDEX_USED;
            if (instance_count == 1 && !index_used && !input_layout.repack_vertices && !input_layout.extended_vertex_source) {
                min_index = UINT32_MAX;
                if (format == SCE_GXM_INDEX_FORMAT_U16) {
                    const uint16_t *data = static_cast<const uint16_t *>(indices_ptr);
                    for (size_t i = 0; i < count; i++)
                        min_index = std::min<uint32_t>(min_index, data[i]);
                } else {
                    const uint32_t *data = static_cast<const uint32_t *>(indices_ptr);
                    for (size_t i = 0; i < count; i++)
                        min_index = std::min<uint32_t>(min_index, data[i]);
                }
            }
            bool index_allocated;
            if (min_index == 0) {
                index_allocated = context.index_stream_ring_buffer.allocate(context.prerender_cmd, index_buffer_size, indices_ptr, false);
            } else {
                context.rebased_indices.resize(index_buffer_size);
                if (format == SCE_GXM_INDEX_FORMAT_U16) {
                    const uint16_t *data = static_cast<const uint16_t *>(indices_ptr);
                    uint16_t *out = reinterpret_cast<uint16_t *>(context.rebased_indices.data());
                    for (size_t i = 0; i < count; i++)
                        out[i] = static_cast<uint16_t>(data[i] - min_index);
                } else {
                    const uint32_t *data = static_cast<const uint32_t *>(indices_ptr);
                    uint32_t *out = reinterpret_cast<uint32_t *>(context.rebased_indices.data());
                    for (size_t i = 0; i < count; i++)
                        out[i] = data[i] - min_index;
                }
                index_allocated = context.index_stream_ring_buffer.allocate(context.prerender_cmd, index_buffer_size, context.rebased_indices.data(), false);
            }
            if (index_allocated) {
                context.render_cmd.bindIndexBuffer(context.index_stream_ring_buffer.handle(), context.index_stream_ring_buffer.data_offset, index_type);
            } else {
                LOG_ERROR("The index ring is full of work not submitted yet, skipping the draw");
                draw_fits = false;
            }
        }
    }

    if ((input_layout.repack_vertices || (!use_memory_mapping && input_layout.extended_vertex_source)) && !max_index && count) {
        if (format == SCE_GXM_INDEX_FORMAT_U16) {
            const auto *data = static_cast<const uint16_t *>(indices_ptr);
            max_index = *std::max_element(data, data + count);
        } else {
            const auto *data = static_cast<const uint32_t *>(indices_ptr);
            max_index = *std::max_element(data, data + count);
        }
        // the vertices are fetched at index + base_vertex
        max_index += static_cast<uint32_t>(std::max(base_vertex, 0));
    }
    // bind the vertex streams
    if (!draw_fits || !bind_vertex_streams(context, mem, instance_count, max_index, min_index)) {
        context.vertex_uniform_storage_allocated = false;
        context.fragment_uniform_storage_allocated = false;
        return;
    }

    const bool is_line_draw = type == SCE_GXM_PRIMITIVE_LINES
        || context.record.front_polygon_mode == SCE_GXM_POLYGON_MODE_LINE
        || context.record.front_polygon_mode == SCE_GXM_POLYGON_MODE_TRIANGLE_LINE;
    sync_draw_viewport(context, is_line_draw, guard_band);

    // the viewport may reach past the band, the scissor ends the draw at its pixels
    vk::Rect2D scissor = context.scissor;
    if (std::array<int32_t, 4> band; renderer::get_guard_band_pixels(context.record, units_per_pixel, viewport_scale, band)) {
        const int64_t left = std::max<int64_t>(scissor.offset.x, band[0]);
        const int64_t top = std::max<int64_t>(scissor.offset.y, band[1]);
        const int64_t right = std::min<int64_t>(static_cast<int64_t>(scissor.offset.x) + scissor.extent.width, band[2]);
        const int64_t bottom = std::min<int64_t>(static_cast<int64_t>(scissor.offset.y) + scissor.extent.height, band[3]);
        scissor = vk::Rect2D{
            { static_cast<int32_t>(left), static_cast<int32_t>(top) },
            { static_cast<uint32_t>(std::max<int64_t>(right - left, 0)), static_cast<uint32_t>(std::max<int64_t>(bottom - top, 0)) }
        };
    }
    if (scissor != context.scissor_set) {
        context.render_cmd.setScissor(0, scissor);
        context.scissor_set = scissor;
    }

    if (ordered_fetch) {
        if (ordered_indices) {
            count = ordered_indices->count;
            if (count)
                context.render_cmd.bindIndexBuffer(ordered_indices->buffer, ordered_indices->offset, index_type);
        }
        const uint32_t vertices_per_primitive = type == SCE_GXM_PRIMITIVE_POINTS ? 1U : type == SCE_GXM_PRIMITIVE_LINES ? 2U
                                                                                                                        : 3U;
#ifdef __SWITCH__
        g_vk_ordered_draws.fetch_add(1, std::memory_order_relaxed);
        g_vk_ordered_primitives.fetch_add(static_cast<uint64_t>(count / vertices_per_primitive) * instance_count, std::memory_order_relaxed);
#endif
        for (uint32_t instance = 0; instance < instance_count; ++instance) {
            for (size_t first = 0; first + vertices_per_primitive <= count; first += vertices_per_primitive) {
                framebuffer_fetch_barrier(context);
                context.render_cmd.drawIndexed(vertices_per_primitive, 1, static_cast<uint32_t>(first), base_vertex, instance);
            }
        }
    } else {
        OverlapCutter::Part last_part{ 0, static_cast<uint32_t>(count) };
        if (uses_framebuffer_fetch && !uses_interlock && context.state.features.direct_fragcolor && !context.record.skip_color_output && instance_count == 1) {
            const std::span<const OverlapCutter::Part> parts = context.overlap_cutter.cut_draw(context.record, mem, indices_ptr, type, format, static_cast<uint32_t>(count), base_vertex);
            for (const OverlapCutter::Part &part : parts.first(parts.size() - 1)) {
                context.render_cmd.drawIndexed(part.index_count, 1, part.first_index, base_vertex, 0);
                framebuffer_fetch_barrier(context);
            }
            last_part = parts.back();
        }
        context.render_cmd.drawIndexed(last_part.index_count, instance_count, last_part.first_index, base_vertex, 0);
    }
    if (maskupdate && count && instance_count && context.record.writing_mask < 0.5f)
        context.render_target->mask_may_reject = true;
    // Diagnostic: the first mask updates, where they land and what they write.
    if (maskupdate && context.state.mask_logs.fetch_add(1, std::memory_order_relaxed) < 24)
        LOG_INFO("Mask update: writes {} with {} vertices x{} in viewport {}x{} at {},{} scissor {}x{} at {},{} | render target {}x{}",
            context.record.writing_mask, count, instance_count, context.viewport.width, context.viewport.height, context.viewport.x,
            context.viewport.y, context.scissor.extent.width, context.scissor.extent.height, context.scissor.offset.x, context.scissor.offset.y,
            context.render_target->width, context.render_target->height);
    if (count && instance_count) {
        record_draw_rect(context);
        context.scene_has_unsynced_color_draw = true;
        if (context.record.front_depth_write_mode == SCE_GXM_DEPTH_WRITE_ENABLED)
            context.scene_wrote_depth = true;
        context.state.surface_cache.mark_surface_written(context.record.color_surface.data.address(),
            context.state.pipeline_cache.render_pass_has_raw_attachment(context.curr_renderpass_info.renderPass));
    }

    context.vertex_uniform_storage_allocated = false;
    context.fragment_uniform_storage_allocated = false;
}

} // namespace renderer::vulkan
