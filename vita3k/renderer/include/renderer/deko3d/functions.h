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

#pragma once

#include <renderer/deko3d/state.h>

struct Config;
struct MemState;

namespace renderer::deko3d {

bool create(std::unique_ptr<renderer::State> &state, const Config &config);

bool create(DKState &state, std::unique_ptr<Context> &context, MemState &mem);
bool create(DKState &state, std::unique_ptr<RenderTarget> &rt, const SceGxmRenderTargetParams &params, const FeatureState &features);
void destroy(DKState &state, std::unique_ptr<RenderTarget> &rt);
bool create(std::unique_ptr<VertexProgram> &vp, DKState &state, const SceGxmProgram &program);
bool create(std::unique_ptr<FragmentProgram> &fp, DKState &state, const SceGxmProgram &program, const SceGxmBlendInfo *blend);

void draw(DKContext &context, SceGxmPrimitiveType type, SceGxmIndexFormat format,
    Ptr<void> indices, size_t count, uint32_t instance_count, MemState &mem, const Config &config, int32_t base_vertex);

void mid_scene_flush(DKContext &context, const SceGxmNotification notification);
void new_frame(DKContext &context);
void signal_sync_object(DKState &state, SceGxmSyncObject *sync_object, uint32_t timestamp);
void resolve_visibility(const MemState &mem, const VisibilityResolveRequest &request);

void set_context(DKContext &context, MemState &mem, DKRenderTarget *rt, const FeatureState &features);
void set_uniform_buffer(DKContext &context, MemState &mem, const ShaderProgram *program, const bool vertex_shader, const int block_num, const int size, Ptr<uint8_t> data);

void sync_clipping(DKContext &context);
void refresh_viewport_and_clipping(DKContext &context);
// records what changed of the viewport, scissor, stencil, depth bias and line width
void flush_dynamic_state(DKContext &context, bool is_line_draw);
void sync_stencil_func(DKContext &context, const bool is_back);
void sync_depth_bias(DKContext &context);
void sync_point_line_width(DKContext &context, const bool is_front);
void sync_texture(DKContext &context, MemState &mem, std::size_t index, SceGxmTexture texture, const Config &config);
void sync_viewport_flat(DKContext &context);
void sync_viewport_real(DKContext &context, const float xOffset, const float yOffset, const float zOffset,
    const float xScale, const float yScale, const float zScale);
void sync_visibility_buffer(DKContext &context, Ptr<uint32_t> buffer, uint32_t stride);
void sync_visibility_index(DKContext &context, bool enable, uint32_t index, bool is_increment);

void refresh_pipeline(DKContext &context);

} // namespace renderer::deko3d
