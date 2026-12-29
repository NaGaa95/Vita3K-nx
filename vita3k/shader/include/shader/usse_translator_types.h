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

#include <gxm/types.h>
#include <shader/usse_types.h>

#include <map>
#include <vector>

namespace spv {
using Id = unsigned int;
} // namespace spv

namespace shader::usse {

using SpirvCode = std::vector<uint32_t>;
using SpirvVarRegBank = spv::Id;

struct SpirvUniformBufferInfo {
    std::uint32_t base;
    std::uint32_t size;
    std::uint32_t index_in_container;
};

struct SamplerInfo {
    spv::Id id;
    uint32_t index;
    DataType component_type;
    uint8_t component_count;
    bool is_cube;
    SceGxmTextureFormat format;
};
using SamplerMap = std::map<uint32_t, SamplerInfo>;

struct SpirvShaderParameters {
    // Mapped to 'pa' (primary attribute) USSE registers
    // for vertex: vertex inputs (vertex attributes)
    // for fragment: fragment inputs (linkage from vertex stage)
    SpirvVarRegBank ins;

    // Mapped to 'sa' (secondary attribute) USSE registers
    SpirvVarRegBank uniforms;

    // Mapped to 'r' (temporary) USSE registers
    SpirvVarRegBank temps;

    // Mapped to 'i' (internal) usse registers
    SpirvVarRegBank internals;

    // Mapped to 'o' (output) USSE registers
    // for vertex: vertex outputs (linkage into fragment stage)
    // for fragment: fragment outputs (color outputs)
    SpirvVarRegBank outs;

    // Mapped to 'idx' (index) USSE registers
    // Use for indexing bank registers dynamically
    SpirvVarRegBank indexes;

    // Mapped to 'p' (predicates) USSE registers
    // Store boolean, use for conditional execution.
    SpirvVarRegBank predicates;

    // Sampler map. Since all banks are a flat array, sampler must be in an explicit bank.
    SamplerMap samplers;

    // Uniform buffer map contains layout info of a UBO inside the big SSBO.
    // only used if memory mapping is not enabled
    std::map<std::uint32_t, SpirvUniformBufferInfo> buffers;

    // when not using buffer device address, contains the storage buffer type
    spv::Id buffer_container;
    // a uniform block instead (deko3d), with the buffers one after the other in an array
    bool buffer_is_uniform_block = false;
    // Secondary attributes that are a copy of the block, and the word they start at. Indexed ones are read from the block,
    // as indexing the bank puts all of it in memory.
    uint32_t block_reg_start = 0;
    uint32_t block_reg_count = 0;
    uint32_t block_reg_word = 0;
    // block with the secondary attributes themselves (Vulkan), a specialization constant tells if it is used
    spv::Id register_block = 0;
    spv::Id has_register_block_constant = 0;
    // storage buffers, with their number in the upper 4 bits of an address
    spv::Id storage_buffers = 0;
    uint32_t storage_buffer_count = 0;
    // register and value of the literals, which can be indexed too
    std::vector<std::pair<uint32_t, spv::Id>> literal_regs;
    int buffer_dirty_member = -1;

    // ids for the given fields in the uniform block container
    int buffer_addresses_id;
    int buffer_bounds_id;
    int viewport_ratio_id;
    int viewport_offset_id;

    int buffer_count = 0;

    // PA registers populated by fragment inputs; exclude them from VPCK clearing.
    std::uint32_t frag_input_pa_regs = 0;

    // when using a thread, texture or literal buffer, if not -1, this fields contain the sa register
    // with the matching address, this assumes of course that this address is not copied somewhere
    // else and that this register is not overwritten
    // the base field is the offset to be applied when reading this buffer (almost always -4)
    int texture_buffer_sa_offset = -1;
    int texture_buffer_base;

    int literal_buffer_sa_offset = -1;
    int literal_buffer_base;

    int thread_buffer_sa_offset = -1;
    int thread_buffer_base;
    spv::Id thread_buffer;
    uint32_t thread_buffer_f32_count = 0;

    spv::Id render_info_id;

    // GLSL ES lacks textureQueryLod
    bool use_surface_lod = false;
    spv::Id has_surface_filter_constant = 0;
    // specialization constants of the fragment programs, 0 when the path is always compiled in
    spv::Id has_iterator_test_constant = 0;
    spv::Id has_texture_viewport_constant = 0;

    spv::Id frag_coord_id = 0;
    spv::Id default_frag_depth_id = 0;
    spv::Id front_facing_id = 0;

    // When using shader interlock, specialization constant telling us if the texture is gamma corrected
    spv::Id is_srgb_constant;
    // Specialization constant enabling the surface cast texture paths
    spv::Id has_surface_casts_constant = 0;
};

using Coord = std::pair<spv::Id, int>;

struct NonDependentTextureQueryCallInfo {
    spv::Id sampler;
    Coord coord;
    int coord_index = 0;
    int sampler_index = 0;

    std::uint32_t dest_offset = 0;
    int store_type = 0; ///< For sampling method later
    int prod_pos = -1;
    int dim = 2;

    DataType component_type;
    uint8_t component_count;
    // Maximum writable components; zero uses component_count.
    uint8_t store_component_count = 0;
    SceGxmTextureFormat format;
};

using NonDependentTextureQueryCallInfos = std::vector<NonDependentTextureQueryCallInfo>;

} // namespace shader::usse
