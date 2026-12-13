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
#include <mutex>
#include <optional>

#include <blockingconcurrentqueue.h>
#include <util/containers.h>
#include <util/fs.h>
#include <vkutil/vkutil.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <utility>
#include <vector>

struct SceGxmProgram;
struct SceGxmFragmentProgram;
struct SceGxmVertexProgram;
enum SceGxmPrimitiveType : uint32_t;
struct MemState;

using Sha256Hash = std::array<uint8_t, 32>;

namespace shader {
struct Hints;
}

namespace renderer {

struct GxmRecordState;

namespace vulkan {
struct VKState;
struct VKContext;
struct CompileRequest;
struct PipelineFragmentProgram;
struct PipelineVertexProgram;
struct VertexInputLayout;

using PipelineCompileQueue = moodycamel::BlockingConcurrentQueue<CompileRequest *>;

class PipelineCache {
    friend struct VKState;

private:
    VKState &state;

    // are we performing pipeline compilation on a parallel thread?
    bool use_async_compilation = false;
    // how many threads are used in case async compilation is enabled
    int nb_worker_threads = 0;

    // does the GPU support vertex attributes with 3 components (like R16G16B16_UNORM), some (like AMD GPUs) don't
    // this is needed when creating the input state
    std::set<vk::Format> unsupported_rgb_vertex_attribute_formats{};
    // does the GPU support SCALED vertex attribute formats (like R8G8_USCALED), some Android GPUs don't
    // we need this information both while creating the pipeline and generating the shader
    bool support_scaled_vertex_attribute;
    // does the GPU support rasterized color attachment (i.e coherent texture fetch)
    // this is needed to properly emulate frag color access in a way similar to opengl framebuffer fetch
    bool support_coherent_framebuffer_fetch;

    // how much time should we wait after the last shader compilation
    // to update the disk-saved shader cache (in seconds)
    static constexpr int pipeline_cache_save_delay = 15;

    vk::PipelineCache pipeline_cache;

    // [color transient][depth load][stencil load][store]
    std::map<vk::Format, vk::RenderPass> render_passes[2][2][2][2];
    std::map<vk::Format, vk::RenderPass> render_passes_with_raw[2][2][2];
    std::set<VkRenderPass> raw_attachment_passes;
    // render passes used along shader interlock
    std::map<vk::Format, vk::RenderPass> shader_interlock_pass;
    vk::RenderPass mask_render_pass;
    vk::ShaderModule mask_test_shader;

    struct ShaderEntry {
        vk::ShaderModule module;
        bool compiling = false;
        std::exception_ptr error;
    };

    struct PipelineEntry {
        std::atomic<vk::Pipeline> pipeline{ nullptr };
        bool requested = false;
    };

    std::mutex shaders_mutex;
    std::condition_variable shaders_ready;
    // because of multithreading, we want the pointers to remain stable
    unordered_map_stable<Sha256Hash, ShaderEntry> shaders;
    unordered_map_stable<Sha256Hash, ShaderEntry> masked_fetch_shaders;
    unordered_map_stable<uint64_t, PipelineEntry> pipelines;

    // The hashes in state.shaders_cache_hashs, kept beside it (with shaders_mutex held):
    // asking the list itself went through all of it, for every shader a game or its
    // preparation loaded (tens of thousands times tens of thousands).
    std::set<Sha256Hash> listed_hashes;
    const void *listed_from = nullptr;
    size_t listed_count = 0;
    bool is_listed(const Sha256Hash &hash);

    vk::ShaderModule load_shader_module(const Sha256Hash &hash, const SceGxmProgram *program = nullptr, const shader::Hints *hints = nullptr, bool maskupdate = false);
    vk::PipelineShaderStageCreateInfo retrieve_shader(const SceGxmProgram *program, const Sha256Hash &hash, bool is_vertex, bool maskupdate, MemState &mem, const shader::Hints &hints, uint32_t specialization = 0);
    vk::PipelineVertexInputStateCreateInfo get_vertex_input_state(const PipelineVertexProgram &vertex_program, MemState &mem);

    // queue containing request sent by the main thread to the compile threads
    PipelineCompileQueue pipeline_compile_queue;
    moodycamel::ProducerToken pipeline_compile_queue_token;
    std::vector<std::thread> worker_threads;

    // each pipeline compiler thread uses this function as its entrypoint
    void compiler_thread(MemState &mem, size_t index);

    // Writes the cache files for these pipeline keys (taken on the render thread,
    // which owns the pipeline map).
    void write_pipeline_cache(const std::vector<uint64_t> &keys);
    std::vector<uint64_t> pipeline_keys() const;
    void saver_thread();
    void start_background_save(); // save_mutex must be held
    void stop_background_save();
    std::thread save_thread;
    std::mutex save_mutex;
    std::condition_variable save_cv;
    std::optional<std::vector<uint64_t>> save_request;
    bool save_stop = false;

    // Translations to write along with the pipeline cache, once the compiling calms down: writing
    // each from its compile thread slowed the compiling and the game's own reads from the SD card.
    static constexpr size_t max_pending_spirv_size = 8 * 1024 * 1024;
    void queue_shader_write(fs::path path, std::vector<uint32_t> &&spirv, const SceGxmProgram &program);
    struct PendingShader {
        fs::path path;
        std::vector<uint32_t> spirv;
        // a copy, the game can free its own
        std::vector<uint32_t> program;
    };
    std::vector<PendingShader> pending_shaders;
    size_t pending_spirv_size = 0;

    vk::Pipeline compile_pipeline(SceGxmPrimitiveType type, vk::RenderPass render_pass, const PipelineVertexProgram &vertex_program_gxm, const PipelineFragmentProgram &fragment_program_gxm, const GxmRecordState &record, const shader::Hints &hints, uint32_t specialization, bool with_raw_attachment, MemState &mem, bool cache_only = false);

public:
    // if not 0, next time the pipeline cache should be saved (in seconds since epoch)
    std::atomic<uint64_t> next_pipeline_cache_save{ std::numeric_limits<uint64_t>::max() };

    // modified by the surface cache, estimates if it is safe to use async pipeline compilation
    // (i.e that it does not causes permanent graphical issues)
    bool can_use_deferred_compilation;

    vk::DescriptorSetLayout uniforms_layout;
    // used for the mask, color attachment
    vk::DescriptorSetLayout attachments_layout;
    std::array<vk::DescriptorSetLayout, 17> vertex_textures_layout;
    std::array<vk::DescriptorSetLayout, 17> fragment_textures_layout;

    // there are at most 16 different textures in the fragment shader, and 16 in the vertex shader
    // first index is vertex, second is fragment
    vk::PipelineLayout pipeline_layouts[17][17] = {};

    PipelineCache(VKState &state);
    ~PipelineCache() { stop_background_save(); }
    void init(bool support_rasterized_order_access);
    void cleanup();

    void read_pipeline_cache();
    void save_pipeline_cache();
    // The same, written by a background thread: an SD card write on the render
    // thread showed up as a stutter. From Vita3K-Plus (nckstwrt).
    void save_pipeline_cache_async();

    vk::RenderPass retrieve_render_pass(vk::Format format, bool depth_load, bool stencil_load, bool force_store, bool is_color_transient, bool no_color = false, bool has_raw_attachment = false);
    bool render_pass_has_raw_attachment(vk::RenderPass pass) const {
        return raw_attachment_passes.count(static_cast<VkRenderPass>(pass)) > 0;
    }
    vk::RenderPass retrieve_mask_render_pass();
    vk::Pipeline retrieve_pipeline(VKContext &context, SceGxmPrimitiveType &type, bool consider_for_async, MemState &mem);
    const VertexInputLayout &vertex_input_layout(const SceGxmVertexProgram &vertex_program) const;

    vk::ShaderModule precompile_shader(const Sha256Hash &hash);
    bool prepare_shader(const SceGxmProgram &program);
    std::vector<Sha256Hash> prepared_shaders_copy();

    void set_async_compilation(bool enable);
};
} // namespace vulkan
} // namespace renderer
