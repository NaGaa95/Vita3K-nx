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

#include <renderer/deko3d/memory.h>

#include <gxm/types.h>
#include <shader/spirv_recompiler.h>
#include <util/containers.h>
#include <util/fs.h>
#include <util/hash.h>

#include <pthread.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct MemState;

namespace renderer {
struct GxmRecordState;
struct VertexProgram;
} // namespace renderer

namespace renderer::deko3d {

struct DKContext;
struct DKState;

// the first bits are the ids of the specialization constants
enum FragmentSpecialization : uint32_t {
    FRAG_SPEC_CASTS = 1 << shader::SURFACE_CAST_SPECIALIZATION_ID,
    FRAG_SPEC_SURFACE_FILTER = 1 << shader::SURFACE_FILTER_SPECIALIZATION_ID,
    FRAG_SPEC_MASK_TEST = 1 << shader::MASK_TEST_SPECIALIZATION_ID,
    // the program that writes the mask
    FRAG_SPEC_MASKUPDATE = 1 << 8,
    // Bit 9 was used by cached raw shaders that expanded packed words to floats.
    FRAG_SPEC_RAW_COLOR = 1 << 10,
};

struct ShaderKey {
    Sha256Hash hash;
    uint32_t variant;

    bool operator==(const ShaderKey &) const = default;
};

struct ShaderKeyHash {
    size_t operator()(const ShaderKey &key) const noexcept;
};

enum struct ShaderStatus : int {
    Unknown,
    Queued,
    Ready,
    Failed
};

struct Shader {
    DkShader handle{};
    std::atomic<ShaderStatus> status{ ShaderStatus::Unknown };
    // gl_ClipDistance elements written by a vertex shader
    uint32_t clip_distances = 0;
    // priority while queued: the last frame that needed it, and SHADER_URGENT
    std::atomic<uint64_t> wanted{ 0 };
};

constexpr uint64_t SHADER_URGENT = uint64_t{ 1 } << 63;

// shaders that need more are refused
constexpr uint32_t PER_WARP_SCRATCH_SIZE = 32 * 1024;

#ifdef __SWITCH2__
// uam2rt compiles one shader at a time
constexpr size_t COMPILER_THREADS = 1;
#else
// one for each copy of uam
constexpr size_t COMPILER_THREADS = 3;
#endif

struct VertexInput {
    std::array<DkVtxAttribState, DK_MAX_VERTEX_ATTRIBS> attributes{};
    uint32_t attribute_count = 0;
    std::array<DkVtxBufferState, DK_MAX_VERTEX_BUFFERS> buffers{};
    uint32_t buffer_count = 0;
    // an attribute too far in its record for the offset field has a buffer of its own
    std::array<uint8_t, DK_MAX_VERTEX_BUFFERS> buffer_stream{};
    std::array<uint32_t, DK_MAX_VERTEX_BUFFERS> buffer_offset{};
    // bytes of a record that the attributes read
    std::array<uint32_t, SCE_GXM_MAX_VERTEX_STREAMS> stream_record_size{};
    uint32_t used_streams = 0;
    uint32_t stream_count = 0;
};

// fixed function state and vertex input as command words, and the shaders
struct Pipeline {
    std::vector<uint32_t> words;
    Shader *vertex = nullptr;
    // null when the fragment program is disabled
    Shader *fragment = nullptr;
    VertexInput input;
    bool reads_color = false;
    // the fragment shader works on raw halves
    bool raw_color = false;
    bool ready = false;
};

void bind_pipeline(DKState &state, const Pipeline &pipeline);

class ShaderCache {
public:
    explicit ShaderCache(DKState &state);
    ~ShaderCache();

    bool init();
    // once the folder of the game is known
    void open_pack();
    void cleanup();
    void set_async_compilation(bool enable);

    // null while the shaders are not ready, unless consider_for_async is false
    const Pipeline *retrieve_pipeline(DKContext &context, SceGxmPrimitiveType type, bool consider_for_async, MemState &mem);
    const VertexInput &vertex_input(const SceGxmVertexProgram &vertex_program);

    // Compiles a program before any draw needs it, from any thread but the render thread.
    // False when it is left to the draws, throws once the translation deadline of the thread has passed.
    bool prepare_shader(const SceGxmProgram &program);
    // the pack remembers which game files were prepared to the end
    bool is_prepared(const std::string &signature);
    void set_prepared(const std::string &signature);
    bool use_prepared_shaders = false;

    // for the renderer's own shaders
    bool load_builtin(Shader &shader, const std::string &name, const std::string &glsl, DkStage stage);

    // copy one 32-bit word of the texels of a 64-bit surface
    Shader word_copy_vertex;
    std::array<Shader, 2> word_copy_fragment;
    Shader p8_fragment;
    Shader pvrt_fragment;

private:
    struct Job;

    DKState &state;
    bool use_async_compilation = false;

    std::mutex shaders_mutex;
    boost::unordered::unordered_node_map<ShaderKey, Shader, ShaderKeyHash> shaders;
    unordered_map_stable<uint64_t, Pipeline> pipelines;
    unordered_map_stable<uint64_t, VertexInput> vertex_inputs;

    // not std::thread: SPIRV-Cross recurses at each branch, which takes more than its 128 KiB of stack
    struct CompilerThread {
        ShaderCache *cache = nullptr;
        size_t index = 0;
        pthread_t thread{};
    };
    std::array<CompilerThread, COMPILER_THREADS> compiler_threads;
    size_t compiler_threads_started = 0;
    std::mutex jobs_mutex;
    std::condition_variable jobs_ready;
    std::vector<std::unique_ptr<Job>> jobs;
    bool stop_compiler = false;
    std::atomic<uint32_t> pending{ 0 };

    // never freed, as deko3d does not reuse the address space of code blocks
    std::mutex code_mutex;
    std::vector<Block> code_blocks;
    uint32_t code_offset = 0;

    // file of compiled shaders, only ever appended to
    struct Pack {
        struct Entry {
            uint64_t offset;
            uint32_t size;
            // clip distances, and PREPARED_ flags
            uint32_t info;
        };
        struct NewEntry {
            std::string name;
            std::vector<uint8_t> dksh;
            uint32_t info;
        };
        // held while the SD card is used, lookups do not take it
        std::mutex file_mutex;
        std::fstream file;
        uint64_t end = 0;

        std::mutex mutex;
        unordered_map_fast<std::string, Entry> entries;
        // by their offset, the shaders that open() came across, until they are read
        unordered_map_fast<uint64_t, std::vector<uint8_t>> loaded;
        std::vector<NewEntry> new_entries;
        size_t new_bytes = 0;

        void open(const fs::path &path);
        void close();
        std::optional<Entry> find(const std::string &name);
        bool read(const Entry &entry, std::vector<uint8_t> &dksh);
        void write(const std::string &name, const uint8_t *dksh, size_t size, uint32_t info);
        // unless everything is set, only once there is enough to write
        void flush(bool everything);
    };
    Pack builtin_pack;
    Pack game_pack;

    // compiled for draws, to be kept for the next preparation
    std::mutex seen_mutex;
    std::vector<std::vector<uint32_t>> seen_programs;

    // records the state of the pipelines
    DkCmdBuf capture_cmd = nullptr;
    Block capture_memory;
    Shader mask_test_shader;

    Shader *retrieve_shader(const ShaderKey &key, bool is_vertex, const SceGxmProgram *program, const shader::Hints &hints, bool allow_async, bool urgent);
    void build_pipeline(Pipeline &pipeline, DKContext &context, MemState &mem);
    void queue_job(std::unique_ptr<Job> job);
    std::string translate(const Job &job, const shader::Hints &hints) const;
    void compile(Job &job, size_t compiler);
    bool compile_prepared(const Job &job, size_t compiler);
    void remember_seen_programs();
    void compiler_loop(size_t compiler);
    // only written to the pack without a shader
    bool compile_glsl(Shader *shader, Pack &pack, const std::string &name, const std::string &glsl, DkStage stage, size_t compiler, uint32_t prepared_for = 0);
    bool load_shader(Shader &shader, Pack &pack, const std::string &name);
    bool load_prepared_shader(Shader &shader, const SceGxmProgram &program, const shader::Hints &hints);
    bool create_shader(Shader &shader, const uint8_t *dksh, size_t size, uint32_t clip_distances);
    std::string pack_file_name() const;
};

} // namespace renderer::deko3d
