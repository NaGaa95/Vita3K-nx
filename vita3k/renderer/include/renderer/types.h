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
#include <renderer/color_store.h>
#include <renderer/commands.h>
#include <renderer/gxm_types.h>
#include <shader/spirv_recompiler.h>
#include <shader/usse_program_analyzer.h>
#include <util/hash.h>

#include <array>
#include <atomic>
#include <bitset>
#include <map>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

static constexpr auto DEFAULT_RES_WIDTH = 960;
static constexpr auto DEFAULT_RES_HEIGHT = 544;

// aspect ratio of the picture the app sends to the display, apps may use a size other than 960x544
inline float display_aspect_ratio(int width, int height) {
    return (width > 0 && height > 0) ? static_cast<float>(width) / static_cast<float>(height) : static_cast<float>(DEFAULT_RES_WIDTH) / DEFAULT_RES_HEIGHT;
}

struct DisplayRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

struct SceGxmProgram;

using UniformBufferSizes = std::array<std::uint32_t, 15>;

namespace renderer {

namespace vulkan {
struct VertexInputLayout;
}

// State types
typedef std::map<Sha256Hash, const SceGxmProgram *> GXPPtrMap;

struct UniformSetRequest {
    const SceGxmProgramParameter *parameter;
    const void *data;
};

enum class Backend : uint32_t {
    OpenGL,
    Vulkan,
    // deko3d on the Switch, drako3d on the Switch 2
    Deko3D
};

enum class GXMState : std::uint16_t {
    RegionClip,
    Program,
    Viewport,
    DepthBias,
    DepthFunc,
    DepthWriteEnable,
    PolygonMode,
    PointLineWidth,
    StencilFunc,
    Texture,
    StencilRef,
    VertexStream,
    TwoSided,
    CullMode,
    UniformBuffer,
    FragmentProgramEnable,
    VisibilityBuffer,
    VisibilityIndex,
    UniformRing,
    TotalState
};

struct RenderTarget;

struct GXMStreamInfo {
    Ptr<const uint8_t> data = Ptr<const uint8_t>(0);
    size_t size = 0;
};

// We separate the following two parts of the stencil state because the first is part of the pipeline creation
// while the second is dynamic
struct GxmStencilStateOp {
    SceGxmStencilFunc func = SCE_GXM_STENCIL_FUNC_ALWAYS;
    SceGxmStencilOp stencil_fail = SCE_GXM_STENCIL_OP_KEEP;
    SceGxmStencilOp depth_fail = SCE_GXM_STENCIL_OP_KEEP;
    SceGxmStencilOp depth_pass = SCE_GXM_STENCIL_OP_KEEP;
};

struct GxmStencilStateValues {
    uint8_t compare_mask = 0xff; // TODO What's the default value?
    uint8_t write_mask = 0xff; // TODO What's the default value?
    uint8_t ref = 0; // TODO What's the default value?
};

// The largest size of a viewport of the host, and the range its edges must be in
struct HostViewportLimits {
    std::array<float, 2> max_size{};
    std::array<float, 2> bounds{};
};

// we hash the first part of this state as a key for the pipeline cache in vulkan
struct GxmRecordState {
    // The shaders translated for the programs and textures, see update_shader_hashes
    Sha256Hash vertex_program_hash;
    Sha256Hash fragment_program_hash;

    SceGxmColorBaseFormat color_base_format;

    SceGxmCullMode cull_mode = SCE_GXM_CULL_NONE;
    SceGxmTwoSidedMode two_sided = SCE_GXM_TWO_SIDED_DISABLED;
    SceGxmRegionClipMode region_clip_mode = SCE_GXM_REGION_CLIP_OUTSIDE;
    SceGxmPolygonMode front_polygon_mode = SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
    SceGxmPolygonMode back_polygon_mode = SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;

    GxmStencilStateOp front_stencil_state_op;
    GxmStencilStateOp back_stencil_state_op;

    SceGxmDepthFunc front_depth_func = SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
    SceGxmDepthFunc back_depth_func = SCE_GXM_DEPTH_FUNC_LESS_EQUAL;

    SceGxmDepthWriteMode front_depth_write_mode = SCE_GXM_DEPTH_WRITE_ENABLED;
    SceGxmDepthWriteMode back_depth_write_mode = SCE_GXM_DEPTH_WRITE_ENABLED;

    SceGxmFragmentProgramMode front_side_fragment_program_mode = SCE_GXM_FRAGMENT_PROGRAM_ENABLED;
    SceGxmFragmentProgramMode back_side_fragment_program_mode = SCE_GXM_FRAGMENT_PROGRAM_ENABLED;

    bool is_maskupdate = false;
    bool is_gamma_corrected = false;
    // the scene has no color surface and nothing can observe the fragment color, see cmd_handle_draw
    bool skip_color_output = false;
    // with the viewport disabled (pre-transformed screen-space vertices), face culling is bypassed
    bool viewport_flat = false;

    bool unclamped_depth = false;
    uint8_t _padding[4] = {};

    // Do not put any state not used for the Vulkan pipeline creation before vertex_streams
    std::array<GXMStreamInfo, SCE_GXM_MAX_VERTEX_STREAMS> vertex_streams;

    // Programs.
    Ptr<SceGxmFragmentProgram> fragment_program;
    Ptr<SceGxmVertexProgram> vertex_program;

    SceGxmColorSurface color_surface{};
    SceGxmDepthStencilSurface depth_stencil_surface;

    std::array<float, 4> viewport_flip = { 1.0f, 1.0f, 1.0f, 1.0f };
    float z_offset = 0.5f;
    float z_scale = 0.5f;
    // x offset, y offset, x scale and y scale of the viewport, a negative scale mirrors
    std::array<float, 4> viewport_xy = { 0.0f, 0.0f, 1.0f, 1.0f };

    GxmStencilStateValues front_stencil_state_values;
    GxmStencilStateValues back_stencil_state_values;

    uint32_t line_width = 1;

    int depth_bias_unit = 0;
    int depth_bias_slope = 0;

    SceIVector2 region_clip_min;
    SceIVector2 region_clip_max;

    float writing_mask = 0.0f;
};

// whether a draw recorded with this state may modify the depth or the stencil buffer
inline bool may_write_depth_stencil(const GxmRecordState &record) {
    const auto stencil_writes = [](const GxmStencilStateOp &op, const GxmStencilStateValues &values) {
        return values.write_mask != 0
            && (op.stencil_fail != SCE_GXM_STENCIL_OP_KEEP || op.depth_fail != SCE_GXM_STENCIL_OP_KEEP || op.depth_pass != SCE_GXM_STENCIL_OP_KEEP);
    };

    if (record.front_depth_write_mode == SCE_GXM_DEPTH_WRITE_ENABLED || stencil_writes(record.front_stencil_state_op, record.front_stencil_state_values))
        return true;

    if (record.two_sided == SCE_GXM_TWO_SIDED_ENABLED)
        return record.back_depth_write_mode == SCE_GXM_DEPTH_WRITE_ENABLED || stencil_writes(record.back_stencil_state_op, record.back_stencil_state_values);

    return false;
}

// On a Vita a fragment beyond the far plane fails a NEVER, LESS, EQUAL or
// LESS_EQUAL depth test; with a depth clamp it would tie at 1.0 and pass.
// Such draws clip it instead, when nothing (a stencil op) depends on the fail.
// From Vita3K-Plus (nckstwrt).
inline bool draw_drops_fragments_beyond_far_plane(const GxmRecordState &record) {
    const auto depth_test_fails = [](SceGxmDepthFunc func) {
        return func == SCE_GXM_DEPTH_FUNC_NEVER || func == SCE_GXM_DEPTH_FUNC_LESS || func == SCE_GXM_DEPTH_FUNC_EQUAL || func == SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
    };
    const auto stencil_quiet = [](const GxmStencilStateOp &op) {
        return (op.func == SCE_GXM_STENCIL_FUNC_ALWAYS || op.stencil_fail == SCE_GXM_STENCIL_OP_KEEP) && op.depth_fail == SCE_GXM_STENCIL_OP_KEEP;
    };
    const bool two_sided = record.two_sided != SCE_GXM_TWO_SIDED_DISABLED;
    const bool front_drops = depth_test_fails(record.front_depth_func) && stencil_quiet(record.front_stencil_state_op);
    const bool back_drops = !two_sided || (depth_test_fails(record.back_depth_func) && stencil_quiet(record.back_stencil_state_op));
    return front_drops && back_drops;
}

// whether the vertex or the fragment program of a draw recorded with this state may store to guest memory
inline bool may_store_to_memory(const GxmRecordState &record, const MemState &mem) {
    const auto stores = [&](const Ptr<const SceGxmProgram> &program) {
        return (program.get(mem)->program_flags & SCE_GXM_PROGRAM_FLAG_BUFFER_STORE) != 0;
    };

    return stores(record.vertex_program.get(mem)->program) || stores(record.fragment_program.get(mem)->program);
}

// How far a ring buffer of default uniforms is used, in bytes since the start
struct UniformRing {
    uint32_t position = 0; // of the buffer the game reserved last
    uint32_t offset = 0; // the same in the ring buffer
    uint32_t marked = 0; // the last position that the render thread gets
    uint32_t submitted = 0; // the last one in a list that was submitted
    std::atomic<uint32_t> read{ 0 }; // the draws before it are done with their uniforms
};

struct Context {
    RenderTarget *current_render_target{};
    // The tiles of the render target that the scene can draw to, all others stay as they were
    SceGxmValidRegion valid_region{};
    GxmRecordState record;
    // The depth and stencil samples that the scene stores to guest memory, and the ones it loads from there first
    DepthStencilDesc stored_samples;
    DepthStencilDesc loaded_samples;
    bool scene_has_draws = false;

    // The pixels of the host images that the scene can draw to, without the resolution multiplier.
    // Without downscale the images of a multisampled scene are twice as large as its render target.
    std::pair<uint32_t, uint32_t> get_drawn_size() const;

    CommandList command_list;
    CommandAllocFunc alloc_func;
    CommandFreeFunc free_func;

    int render_finish_status = 0;
    int notification_finish_status = 0;

    // vertex and fragment
    std::array<UniformRing, 2> uniform_rings;

#ifdef __SWITCH__
    // Guest-side emission dedup: material-sorted engines re-set identical state
    // on consecutive draws, and each re-set costs a command plus render-thread
    // handling.
    bool emission_dedup_valid = false;
    uint32_t dedup_program_addr[2] = {};
    uint64_t dedup_texture[SCE_GXM_MAX_TEXTURE_UNITS * 2][2] = {};
    uint64_t dedup_texture_set = 0;
    uint64_t dedup_scalar[2][8] = {};
    uint16_t dedup_scalar_set[2] = {};

    void clear_emission_dedup() {
        emission_dedup_valid = false;
        memset(dedup_program_addr, 0, sizeof(dedup_program_addr));
        dedup_texture_set = 0;
        dedup_scalar_set[0] = 0;
        dedup_scalar_set[1] = 0;
    }
#endif

    Sha256Hash last_draw_fragment_program_hash;
    Sha256Hash last_draw_vertex_program_hash;

    std::map<int, std::vector<uint8_t>> ubo_data;

    shader::Hints shader_hints;

    virtual ~Context() = default;
};

typedef std::bitset<SCE_GXM_MAX_TEXTURE_UNITS> TextureInfo;

struct ShaderProgram {
    Sha256Hash hash;
    UniformBufferSizes uniform_buffer_sizes; // Size of the buffer in 4-bytes unit
    UniformBufferSizes uniform_buffer_data_offsets; // Offset of the buffer in 4-bytes unit
    size_t max_total_uniform_buffer_storage;
    bool buffer_store = false;
    // What a draw can read of each buffer in bytes, 0 when it is not known (Vulkan)
    UniformBufferSizes uniform_read_sizes{};
    // empty when the registers are loaded from the address of the buffers (Vulkan)
    shader::RegisterBlockLayout register_block;
    shader::Deko3DBufferLayout deko3d_buffers;
    uint16_t buffer_count; // max buffer index used by the shader + 1

    uint16_t texture_count; // max texture index used by the shader + 1
    TextureInfo textures_used; // textures_used[i] is true if and only if the i-th texture is used by the shader
};

struct FragmentProgram : ShaderProgram {
    SceGxmOutputRegisterFormat output_register_format = SCE_GXM_OUTPUT_REGISTER_FORMAT_DECLARED;
};

struct VertexProgram : ShaderProgram {
    shader::usse::AttributeInformationMap attribute_infos;
    std::shared_ptr<const vulkan::VertexInputLayout> vulkan_vertex_input;
    uint32_t varying_location_mask = 0x00ffffff;
};

// A program of the shader cache manifest, shared by both backends. The hashes are those of update_shader_hashes.
struct ShadersHash {
    // OpenGL only: the variant of the program which writes the window depth (see shader::Hints::gl_depth_replacement)
    static constexpr uint32_t GL_DEPTH_REPLACEMENT = 1 << 0;

    Sha256Hash frag;
    Sha256Hash vert;
    uint32_t flags = 0;

    bool operator==(const ShadersHash &) const = default;
};

struct RenderTarget {
    int holder;
    SceGxmMultisampleMode multisample_mode;
    bool has_macroblock_sync;
    // a scene of this render target without color surface read the fragment color back in a way that can affect depth or stencil
    bool color_observed_without_surface = false;
    // In guest pixels, whatever the resolution multiplier is
    uint16_t guest_width;
    uint16_t guest_height;
    uint16_t macroblock_width;
    uint16_t macroblock_height;
    virtual ~RenderTarget() = default;
};

} // namespace renderer
