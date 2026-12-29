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
#include <shader/usse_translator_types.h>
#include <shader/usse_types.h>

#include <features/state.h>

#include <array>
#include <string>
#include <utility>
#include <vector>

namespace shader {

static constexpr int COLOR_ATTACHMENT_TEXTURE_SLOT_IMAGE = 0;
static constexpr int MASK_TEXTURE_SLOT_IMAGE = 1;
static constexpr int COLOR_ATTACHMENT_RAW_TEXTURE_SLOT_IMAGE = 3;
// texture unit of the mask in OpenGL SPIR-V shaders, after the fragment and vertex textures
static constexpr int MASK_TEXTURE_SLOT_SAMPLER = 32;
static constexpr uint32_t CURRENT_VERSION = 81;
// fragment shader using the rendering surface as a storage image (because of shader interlock) have a line
// layout (constant_id = GAMMA_CORRECTION_SPECIALIZATIO_ID) const bool is_srgb = false;
// Setting this constant to true performs gamma correction in the shader
static constexpr uint32_t GAMMA_CORRECTION_SPECIALIZATION_ID = 0;
// Setting this constant to true enables the surface cast texture paths
static constexpr uint32_t SURFACE_CAST_SPECIALIZATION_ID = 1;
// Setting this constant to true enables the filter for upscaled surfaces
static constexpr uint32_t SURFACE_FILTER_SPECIALIZATION_ID = 2;
// Setting this constant to false removes the mask test
static constexpr uint32_t MASK_TEST_SPECIALIZATION_ID = 3;
// Setting this constant to false removes the test of the iterators the vertex program does not write
static constexpr uint32_t ITERATOR_TEST_SPECIALIZATION_ID = 4;
// Setting this constant to false removes the texture viewport
static constexpr uint32_t TEXTURE_VIEWPORT_SPECIALIZATION_ID = 5;
// Setting this constant to true loads the registers from the uniform block
static constexpr uint32_t REGISTER_BLOCK_SPECIALIZATION_ID = 6;
// Setting this constant to true reads the color from the integer copy of a F16F16F16F16 surface, which keeps its bits
static constexpr uint32_t RAW_COLOR_SPECIALIZATION_ID = 7;

// Bindings of the shaders made for deko3d, where each stage has its own
static constexpr int DEKO3D_RENDER_INFO_BINDING = 0;
static constexpr int DEKO3D_UNIFORM_BUFFER_BINDING = 1;
// storage buffers are numbered on their own
static constexpr int DEKO3D_STORAGE_BUFFER_BINDING = 0;
// after the textures of the fragment program
static constexpr int DEKO3D_COLOR_ATTACHMENT_TEXTURE_SLOT = 16;
static constexpr int DEKO3D_MASK_TEXTURE_SLOT = 17;

// Uniform block with the secondary attributes a program starts with (Vulkan), empty when none comes from a buffer
struct RegisterBlockLayout {
    // in bytes
    uint32_t size = 0;
    // what is loaded of each uniform buffer
    std::array<uint32_t, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> offsets{};
    std::array<uint32_t, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> sizes{};
    std::vector<std::pair<uint32_t, float>> literals;
    // buffers the program also reads through their address
    uint32_t addressed_buffers = 0;
};
RegisterBlockLayout get_register_block_layout(const SceGxmProgram &program);
// if the program sets an index register and has a secondary program, which can write to the registers with the uniforms
bool may_index_written_uniforms(const SceGxmProgram &program);
static constexpr uint32_t MAX_REGISTER_BLOCK_SIZE = 512;

// The uniform buffers of a program are in one uniform block. If they do not fit, or if the program writes to them, they are
// storage buffers and the block only has the part loaded in registers.
struct Deko3DBufferLayout {
    bool storage = false;
    // numbered like the uniform buffers of the renderer
    uint32_t storage_count = 0;
    // bitmask of host buffer indices actually accessed via storage buffers
    uint16_t storage_mask = 0;
    // the ones of them that the program may write to
    uint16_t store_mask = 0;
    // in bytes, for programs with storage buffers
    uint32_t block_size = 0;
    std::array<uint32_t, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> block_offsets{};
    std::array<uint32_t, SCE_GXM_REAL_MAX_UNIFORM_BUFFER> block_sizes{};
};
Deko3DBufferLayout get_deko3d_buffer_layout(const SceGxmProgram &program);

enum struct Target {
    GLSLOpenGL,
    SpirVOpenGL,
    SpirVVulkan,
    // GLSL for uam, like the Vulkan shaders
    GLSLDeko3D
};

// Hints given while compiling the shader
// For example, the gxp shader knows at runtime the swizzle of the color surface
// or the format / number of components of the sampled images, but we can't
struct Hints {
    // used when symbols are stripped
    // also used when scaled attribute formats are not supported and conversion must be done in the shader
    const std::vector<SceGxmVertexAttribute> *attributes;
    // color format of the surface, used for the opengl renderer when the GPU does not support features.support_unknown_format
    // I'm asking for the format instead of the base format as the swizzle might be used in future updates for surfaces with only 1 or 2 components
    SceGxmColorFormat color_format;
    bool masked_framebuffer_fetch = false;
    bool gl_depth_replacement = false;

    // we need to have the texture formats of the sampled textures in three cases:
    // - when doing dependent texture queries with unknown format we need to know the format
    // - when sampling, we need to know the component count of a texture
    // - when sampling into halves, a Vita converts U16 and S16 textures in another way (has_low_byte_halves)
    SceGxmTextureFormat vertex_textures[SCE_GXM_MAX_TEXTURE_UNITS];
    SceGxmTextureFormat fragment_textures[SCE_GXM_MAX_TEXTURE_UNITS];

    SceGxmOutputRegisterFormat output_register_format = SCE_GXM_OUTPUT_REGISTER_FORMAT_DECLARED;
};

// The type of the output registers of a native color program, unless the program decides it
SceGxmParameterType get_native_output_type(const SceGxmProgram &program, SceGxmOutputRegisterFormat format);

struct GeneratedShader {
    std::string glsl;
    usse::SpirvCode spirv;
};

// Dump generated SPIR-V disassembly up to this point
void spirv_disasm_print(const usse::SpirvCode &spirv_binary, std::string *spirv_dump = nullptr);

// the returned object will only have its glsl or spirv field non-empty depending on the target
GeneratedShader convert_gxp(const SceGxmProgram &program, const std::string &shader_hash, const FeatureState &features, const Target target, const Hints &hints, bool maskupdate = false,
    bool force_shader_debug = false, const std::function<bool(const std::string &ext, const std::string &dump)> &dumper = nullptr);

usse::SpirvCode create_mask_test_shader();
usse::SpirvCode create_visibility_reduce_shader();

void convert_gxp_to_glsl_from_filepath(const std::string &shader_filepath_utf8);

} // namespace shader
