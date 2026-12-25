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

#include <renderer/deko3d/shader_cache.h>

#include <renderer/deko3d/gxm_to_deko3d.h>
#include <renderer/deko3d/state.h>
#include <renderer/deko3d/types.h>
#include <renderer/deko3d/uam_bridge.h>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <renderer/shaders.h>
#include <renderer/types.h>
#include <shader/gxp_parser.h>
#include <shader/spirv_recompiler.h>
#include <shader/usse_program_analyzer.h>
#include <util/align.h>
#include <util/fs.h>
#include <util/hash.h>
#include <util/log.h>
#include <util/private_heap.h>
#include <util/switch_thread.h>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <switch.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <future>

namespace renderer::deko3d {

constexpr uint32_t CODE_BLOCK_SIZE = 2 * 1024 * 1024;
constexpr size_t COMPILER_STACK_SIZE = 4 * 1024 * 1024;
constexpr uint32_t PACK_MAGIC = 0x4B504B44; // DKPK
constexpr uint32_t PACK_VERSION = 1;
constexpr uint32_t MAX_SHADER_SIZE = 4 * 1024 * 1024;

// 32 vertex attributes, 16 vertex buffers and the fixed function state
constexpr uint32_t MAX_PIPELINE_WORDS = 512;

// apart from the other renderers, which empty their folders when their caches are outdated
#ifdef __SWITCH2__
constexpr const char *PACK_FOLDER = "shaders-drako3d";
#else
constexpr const char *PACK_FOLDER = "shaders-deko3d";
#endif

struct DkshHeader {
    uint32_t magic;
    uint32_t header_size;
    uint32_t control_size;
    uint32_t code_size;
    uint32_t programs_offset;
    uint32_t program_count;
};

// start of the 64 byte program header
struct DkshProgram {
    uint32_t type;
    uint32_t entry;
    uint32_t gprs;
    uint32_t constants_offset;
    uint32_t constants_size;
    uint32_t scratch_size;
};

constexpr uint32_t DKSH_MAGIC = 0x48534B44;

// A prepared shader is for 8-bit color textures and the output type its program declares, unless others give the same code
constexpr uint32_t PREPARED_CLIP_DISTANCES = 0xFFFF;
constexpr uint32_t PREPARED_ANY_TEXTURE = 1 << 16;
constexpr uint32_t PREPARED_ANY_OUTPUT = 1 << 17;

struct ShaderCache::Job {
    // null when a program is prepared
    Shader *shader = nullptr;
    std::promise<bool> prepared;
    std::chrono::steady_clock::time_point deadline = shader::usse::get_translation_deadline();
    ShaderKey key;
    bool is_vertex;
    // copies, as the game can free its programs at any time
    std::vector<uint32_t> program;
    std::vector<SceGxmVertexAttribute> attributes;
    shader::Hints hints;
};

size_t ShaderKeyHash::operator()(const ShaderKey &key) const noexcept {
    return XXH3_64bits_withSeed(key.hash.data(), key.hash.size(), key.variant);
}

// Size of the record containing what is needed for the pipeline construction (what is after is dynamic state)
constexpr size_t record_pipeline_len = offsetof(GxmRecordState, vertex_streams);

// The pipeline's key: the record without the fields its creation never reads, so
// draws that differ only there share one pipeline.
static uint64_t hash_pipeline_record(const GxmRecordState &record) {
    alignas(8) uint8_t block[record_pipeline_len];
    memcpy(block, &record, record_pipeline_len);
    const auto zero = [&](const auto &field) {
        const size_t off = reinterpret_cast<const uint8_t *>(&field) - reinterpret_cast<const uint8_t *>(&record);
        memset(block + off, 0, sizeof(field));
    };
    zero(record.region_clip_mode);
    zero(record.back_polygon_mode);
    zero(record.back_depth_func);
    zero(record.back_depth_write_mode);
    zero(record.back_side_fragment_program_mode);
    if (record.two_sided != SCE_GXM_TWO_SIDED_ENABLED)
        zero(record.back_stencil_state_op);
    zero(record.viewport_flat);
    if (record.viewport_flat)
        zero(record.cull_mode);
    return XXH3_64bits(block, record_pipeline_len);
}

// A shader's translation depends on its GXP and, for some draws, on more: a fragment
// program's colour target when it has one channel or two F32 channels (where the colour
// is read from, and F16 results kept at F32), and a vertex program's attributes when its
// GXP declares none (stripped symbols). Those draws get their own key. The hash is
// the one of the program and its textures (update_shader_hashes).
static bool is_translated_for_target(const shader::Hints &hints) {
    return gxm::one_channel_source_component(hints.color_format) > 0 || gxm::get_base_format(hints.color_format) == SCE_GXM_COLOR_BASE_FORMAT_F32F32;
}

static Sha256Hash fragment_shader_key(const Sha256Hash &hash, const SceGxmProgram *program, const shader::Hints &hints) {
    // how they are translated has changed since the first caches
    const bool indexes_uniforms = program && shader::may_index_written_uniforms(*program);
    const bool storage_buffers = program && shader::get_deko3d_buffer_layout(*program).storage;
    if (!is_translated_for_target(hints) && !indexes_uniforms && !storage_buffers)
        return hash;
    std::vector<uint8_t> keyed(hash.begin(), hash.end());
    if (is_translated_for_target(hints)) {
        keyed.push_back('C');
        keyed.push_back(static_cast<uint8_t>(std::max(gxm::one_channel_source_component(hints.color_format), 0)));
        keyed.push_back(gxm::get_base_format(hints.color_format) == SCE_GXM_COLOR_BASE_FORMAT_F32F32 ? 1 : 0);
    }
    if (indexes_uniforms)
        keyed.push_back('I');
    if (storage_buffers)
        keyed.push_back('S');
    return sha256(keyed.data(), keyed.size());
}

static Sha256Hash vertex_shader_key(const Sha256Hash &hash, const SceGxmVertexProgram &vertex_program, const SceGxmProgram *program) {
    const VertexProgram &data = *vertex_program.renderer_data;
    const bool stripped = data.attribute_infos.empty() && program && program->primary_reg_count != 0;
    // how they are translated has changed since the first caches
    const bool draws_points = program && (gxp::get_vertex_outputs(*program) & SCE_GXM_VERTEX_PROGRAM_OUTPUT_PSIZE);
    const bool indexes_uniforms = program && shader::may_index_written_uniforms(*program);
    const bool storage_buffers = data.deko3d_buffers.storage;
    if (!draws_points && !stripped && !indexes_uniforms && !storage_buffers)
        return hash;
    std::vector<uint8_t> keyed(hash.begin(), hash.end());
    if (draws_points)
        keyed.push_back('P');
    if (indexes_uniforms)
        keyed.push_back('I');
    if (storage_buffers)
        keyed.push_back('S');
    keyed.push_back('A');
    for (const SceGxmVertexAttribute &attribute : vertex_program.attributes) {
        keyed.push_back(static_cast<uint8_t>(attribute.regIndex & 0xff));
        keyed.push_back(static_cast<uint8_t>(attribute.regIndex >> 8));
        keyed.push_back(attribute.componentCount);
        keyed.push_back(static_cast<uint8_t>(attribute.format));
    }
    return sha256(keyed.data(), keyed.size());
}

static std::string get_shader_name(bool is_vertex, const ShaderKey &key) {
    return fmt::format("{}{}-{:x}", is_vertex ? 'v' : 'f', hex_string(key.hash), key.variant);
}

// with the hash of the program alone
static std::string get_prepared_name(const SceGxmProgram &program) {
    return fmt::format("{}{}-p{}{}", program.is_vertex() ? 'v' : 'f', hex_string(sha256(&program, program.size)),
        shader::may_index_written_uniforms(program) ? "i" : "",
        shader::get_deko3d_buffer_layout(program).storage ? "s" : "");
}

static std::vector<uint32_t> copy_program(const SceGxmProgram &program) {
    std::vector<uint32_t> copy((program.size + sizeof(uint32_t) - 1) / sizeof(uint32_t));
    std::memcpy(copy.data(), &program, program.size);
    return copy;
}

void ShaderCache::Pack::open(const fs::path &path) {
    const std::scoped_lock lock(file_mutex, mutex);
    entries.clear();
    loaded.clear();
    new_entries.clear();
    new_bytes = 0;
    end = 0;
    if (file.is_open())
        file.close();

    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    file.open(path, std::ios::in | std::ios::out | std::ios::binary);
    if (!file.is_open()) {
        std::ofstream(path, std::ios::binary).close();
        file.open(path, std::ios::in | std::ios::out | std::ios::binary);
        if (!file.is_open()) {
            LOG_WARN("Could not open the shader pack {}", path);
            return;
        }
    }

    file.seekg(0, std::ios::end);
    const std::streamoff raw_size = file.tellg();
    if (raw_size < 0) {
        LOG_WARN("Could not read the shader pack {}", path);
        file.close();
        return;
    }
    const uint64_t size = static_cast<uint64_t>(raw_size);

    // in large blocks, as a game can have thousands of records
    std::vector<uint8_t> block(256 * 1024);
    uint64_t block_start = 0;
    size_t block_size = 0;
    const auto read_at = [&](uint64_t offset, void *data, size_t length) {
        if (offset + length > size)
            return false;
        if (offset < block_start || offset + length > block_start + block_size) {
            block_start = offset;
            block_size = static_cast<size_t>(std::min<uint64_t>(block.size(), size - offset));
            file.seekg(offset);
            if (!file.read(reinterpret_cast<char *>(block.data()), block_size)) {
                block_size = 0;
                return false;
            }
        }
        memcpy(data, block.data() + (offset - block_start), length);
        return true;
    };

    uint32_t header[2] = {};
    if (read_at(0, header, sizeof(header)) && header[0] == PACK_MAGIC && header[1] == PACK_VERSION) {
        end = sizeof(header);
        // the whole file is read for the names, and a draw should not wait for the SD card to read it again
        constexpr size_t MAX_LOADED_BYTES = 32 * 1024 * 1024;
        size_t loaded_bytes = 0;
        // a record cut by a power off ends the pack and is written over
        uint32_t record[3];
        while (read_at(end, record, sizeof(record))) {
            const uint32_t name_size = record[0];
            const uint32_t shader_size = record[2];
            const uint64_t data = end + sizeof(record) + name_size;
            if (name_size == 0 || name_size > 256 || shader_size == 0 || shader_size > MAX_SHADER_SIZE || data + shader_size > size)
                break;
            std::string name(name_size, '\0');
            if (!read_at(end + sizeof(record), name.data(), name_size))
                break;
            if (shader_size <= block.size() && loaded_bytes + shader_size <= MAX_LOADED_BYTES) {
                std::vector<uint8_t> dksh(shader_size);
                if (!read_at(data, dksh.data(), shader_size))
                    break;
                loaded.emplace(data, std::move(dksh));
                loaded_bytes += shader_size;
            }
            entries[std::move(name)] = { data, shader_size, record[1] };
            end = data + shader_size;
        }
    }
    file.clear();

    if (end == 0) {
        header[0] = PACK_MAGIC;
        header[1] = PACK_VERSION;
        file.seekp(0);
        file.write(reinterpret_cast<const char *>(header), sizeof(header));
        file.flush();
        if (!file) {
            LOG_WARN("Could not initialize the shader pack {}", path);
            file.close();
            return;
        }
        end = sizeof(header);
    }
    if (end < size) {
        file.close();
        fs::resize_file(path, end, error);
        file.open(path, std::ios::in | std::ios::out | std::ios::binary);
        if (!file.is_open()) {
            LOG_WARN("Could not reopen the shader pack {} after trimming", path);
            entries.clear();
            end = 0;
            return;
        }
    }
}

void ShaderCache::Pack::close() {
    flush(true);
    const std::scoped_lock lock(file_mutex, mutex);
    if (file.is_open())
        file.close();
    entries.clear();
    loaded.clear();
    new_entries.clear();
    new_bytes = 0;
}

std::optional<ShaderCache::Pack::Entry> ShaderCache::Pack::find(const std::string &name) {
    const std::lock_guard<std::mutex> lock(mutex);
    const auto it = entries.find(name);
    return it == entries.end() ? std::nullopt : std::make_optional(it->second);
}

bool ShaderCache::Pack::read(const Entry &entry, std::vector<uint8_t> &dksh) {
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (const auto it = loaded.find(entry.offset); it != loaded.end()) {
            dksh = std::move(it->second);
            loaded.erase(it);
            return true;
        }
    }
    const std::lock_guard<std::mutex> lock(file_mutex);
    if (!file.is_open())
        return false;
    dksh.resize(entry.size);
    file.clear();
    file.seekg(entry.offset);
    if (!file.read(reinterpret_cast<char *>(dksh.data()), dksh.size())) {
        file.clear();
        return false;
    }
    return true;
}

void ShaderCache::Pack::write(const std::string &name, const uint8_t *dksh, size_t size, uint32_t info) {
    if (name.empty() || name.size() > 256 || !dksh || size == 0 || size > MAX_SHADER_SIZE)
        return;
    const std::lock_guard<std::mutex> lock(mutex);
    if (entries.contains(name))
        return;
    new_entries.push_back({ name, std::vector<uint8_t>(dksh, dksh + size), info });
    new_bytes += size;
}

void ShaderCache::Pack::flush(const bool everything) {
    // the SD card takes as long to write one shader as many
    constexpr size_t enough_bytes = 64 * 1024;

    const std::lock_guard<std::mutex> file_lock(file_mutex);
    std::vector<NewEntry> added;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (new_entries.empty() || (!everything && new_bytes < enough_bytes))
            return;
        added.swap(new_entries);
        new_bytes = 0;
    }
    if (!file.is_open())
        return;

    std::vector<uint8_t> records;
    std::vector<uint64_t> offsets;
    for (const NewEntry &entry : added) {
        const uint32_t record[3] = { static_cast<uint32_t>(entry.name.size()), entry.info, static_cast<uint32_t>(entry.dksh.size()) };
        const auto *const record_bytes = reinterpret_cast<const uint8_t *>(record);
        records.insert(records.end(), record_bytes, record_bytes + sizeof(record));
        records.insert(records.end(), entry.name.begin(), entry.name.end());
        offsets.push_back(end + records.size());
        records.insert(records.end(), entry.dksh.begin(), entry.dksh.end());
    }
    file.clear();
    file.seekp(end);
    file.write(reinterpret_cast<const char *>(records.data()), records.size());
    file.flush();
    if (!file) {
        LOG_WARN("Failed to write {} shaders ({} bytes) to the shader pack", added.size(), records.size());
        file.clear();
        return;
    }
    end += records.size();

    const std::lock_guard<std::mutex> lock(mutex);
    for (size_t i = 0; i < added.size(); i++)
        entries[added[i].name] = { offsets[i], static_cast<uint32_t>(added[i].dksh.size()), added[i].info };
}

ShaderCache::ShaderCache(DKState &state)
    : state(state) {
}

ShaderCache::~ShaderCache() {
    cleanup();
}

std::string ShaderCache::pack_file_name() const {
    // anything that changes the translation or the compiler needs another pack
    return fmt::format("v{}-{}-{:x}.pack", shader::CURRENT_VERSION, VITA3K_UAM_REVISION, state.get_features_mask());
}

bool ShaderCache::init() {
    if (!capture_memory.create(state.device, 4096, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached))
        return false;
    DkCmdBufMaker maker;
    dkCmdBufMakerDefaults(&maker, state.device);
    capture_cmd = dkCmdBufCreate(&maker);
    if (!capture_cmd)
        return false;
    dkCmdBufAddMemory(capture_cmd, capture_memory.handle, 0, capture_memory.size);

    builtin_pack.open(state.cache_path / PACK_FOLDER / fmt::format("builtin-{}.pack", VITA3K_UAM_REVISION));

    stop_compiler = false;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, COMPILER_STACK_SIZE);
    const auto run = [](void *data) -> void * {
        const auto &compiler = *static_cast<const CompilerThread *>(data);
        compiler.cache->compiler_loop(compiler.index);
        return nullptr;
    };
    int error = 0;
    for (size_t i = 0; i < compiler_threads.size() && !error; i++) {
        compiler_threads[i].cache = this;
        compiler_threads[i].index = i;
        error = pthread_create(&compiler_threads[i].thread, &attributes, run, &compiler_threads[i]);
        if (!error)
            compiler_threads_started++;
    }
    pthread_attr_destroy(&attributes);
    if (error)
        LOG_ERROR("Could not start a shader compiler thread ({}), {} are running", error, compiler_threads_started);
    if (compiler_threads_started == 0)
        return false;

    static const char *const mask_test_source = R"(#version 460
layout(binding = 17) uniform sampler2D f_mask;
void main() {
    if (all(lessThan(texelFetch(f_mask, ivec2(gl_FragCoord.xy), 0), vec4(0.5))))
        discard;
}
)";
    static const char *const word_copy_vertex_source = R"(#version 460
void main() {
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
)";
    static const char *const word_copy_fragment_source = R"(#version 460
layout(binding = 0) uniform usampler2D surface;
layout(location = 0) out uint word;
void main() {
    word = texelFetch(surface, ivec2(gl_FragCoord.xy), 0).WORD;
}
)";
    bool loaded = load_builtin(word_copy_vertex, "word_copy.vert", word_copy_vertex_source, DkStage_Vertex);
    for (size_t i = 0; i < word_copy_fragment.size(); i++) {
        std::string source = word_copy_fragment_source;
        source.replace(source.find("WORD"), 4, i == 0 ? "x" : "y");
        loaded &= load_builtin(word_copy_fragment[i], fmt::format("word_copy_{}.frag", i), source, DkStage_Fragment);
    }
    // Square swizzled P8 images store the y bits in the even positions and x in the odd ones.
    static const char *const p8_source = R"(#version 460
layout(std430, binding = 0) readonly buffer Palette { uint colors[256]; };
layout(std430, binding = 1) readonly buffer Indices { uint indices[]; };
layout(location = 0) out uint color;
void main() {
    uvec2 p = uvec2(gl_FragCoord.xy);
    p = (p | (p << 8u)) & 0x00ff00ffu;
    p = (p | (p << 4u)) & 0x0f0f0f0fu;
    p = (p | (p << 2u)) & 0x33333333u;
    p = (p | (p << 1u)) & 0x55555555u;
    uint address = (p.x << 1u) | p.y;
    uint index = (indices[address >> 2u] >> ((address & 3u) * 8u)) & 255u;
    color = colors[index];
}
)";
    // The CPU conversion remains available if these optional shaders fail to compile.
    load_builtin(p8_fragment, "p8.frag", p8_source, DkStage_Fragment);
    // PVRTC-I and PVRTC-II (4bpp and 2bpp) decoder matching pvr::PVRTDecompressPVRTC bit-for-bit.
    static const char *const pvrt_source = R"(#version 460
layout(std430, binding = 0) readonly buffer Params {
    uint num_x_words;
    uint num_y_words;
    uint word_offset;
    uint flags;
};
layout(std430, binding = 1) readonly buffer Data { uint words[]; };
layout(location = 0) out uint color;

const uint PAL_TABLE[16] = uint[16](
    0x000u, 0x688u, 0x688u, 0x688u,
    0xb08u, 0xa88u, 0x688u, 0x68eu,
    0xb08u, 0xb08u, 0x738u, 0x6beu,
    0xb08u, 0xb38u, 0xb3eu, 0x73eu
);

uint twiddle(uint x, uint y, uint nx, uint ny) {
    uint min_dim = min(nx, ny);
    uint max_val = (ny < nx) ? x : y;
    uint res = 0u;
    uint sb = 1u;
    uint db = 1u;
    uint sh = 0u;
    while (sb < min_dim) {
        if ((y & sb) != 0u)
            res |= db;
        if ((x & sb) != 0u)
            res |= (db << 1u);
        sb <<= 1u;
        db <<= 2u;
        sh += 1u;
    }
    return res | ((max_val >> sh) << (sh << 1u));
}

uvec2 fetch_word(uint bx, uint by) {
    uint idx = word_offset + (twiddle(bx, by, num_x_words, num_y_words) << 1u);
    return uvec2(words[idx], words[idx + 1u]);
}

uvec4 get_color_a(uint c, uint is_pvrt2) {
    uint opaque_mask = (is_pvrt2 != 0u) ? 0x80000000u : 0x8000u;
    if ((c & opaque_mask) != 0u) {
        return uvec4(
            (c & 0x7c00u) >> 10u,
            (c & 0x03e0u) >> 5u,
            (c & 0x001eu) | ((c & 0x001eu) >> 4u),
            15u);
    }
    return uvec4(
        ((c & 0x0f00u) >> 7u) | ((c & 0x0f00u) >> 11u),
        ((c & 0x00f0u) >> 3u) | ((c & 0x00f0u) >> 7u),
        ((c & 0x000eu) << 1u) | ((c & 0x000eu) >> 2u),
        (c & 0x7000u) >> 11u);
}

uvec4 get_color_b(uint c, uint is_pvrt2) {
    if ((c & 0x80000000u) != 0u) {
        return uvec4(
            (c & 0x7c000000u) >> 26u,
            (c & 0x03e00000u) >> 21u,
            (c & 0x001f0000u) >> 16u,
            15u);
    }
    return uvec4(
        ((c & 0x0f000000u) >> 23u) | ((c & 0x0f000000u) >> 27u),
        ((c & 0x00f00000u) >> 19u) | ((c & 0x00f00000u) >> 23u),
        ((c & 0x000f0000u) >> 15u) | ((c & 0x000f0000u) >> 19u),
        ((c & 0x70000000u) >> 27u) | is_pvrt2);
}

uvec4 expand_color(uvec4 c) {
    return uvec4((c.rgb << 3u) + (c.rgb >> 2u), (c.a << 4u) + c.a);
}

uint rep_val0(uint v) {
    return (v == 0u) ? 0u : ((v == 1u) ? 3u : ((v == 2u) ? 5u : 8u));
}

uint stored_mod_2bpp(uint x, uint y, uint x_mask, uint y_mask) {
    uint wx = x & x_mask;
    uint wy = y & y_mask;
    uvec2 w = fetch_word(wx >> 3u, wy >> 2u);
    uint ox = wx & 7u;
    uint oy = wy & 3u;
    if ((w.y & 1u) == 0u) {
        return (((w.x >> (oy * 8u + ox)) & 1u) != 0u) ? 8u : 0u;
    }
    uint mb = w.x;
    if ((mb & 1u) != 0u) {
        if ((mb & (1u << 21u)) != 0u)
            mb |= (1u << 20u);
        else
            mb &= ~(1u << 20u);
    }
    if ((mb & 2u) != 0u)
        mb |= 1u;
    else
        mb &= ~1u;
    uint cell = (oy << 2u) + (ox >> 1u);
    return rep_val0((mb >> (cell << 1u)) & 3u);
}

void main() {
    uvec2 p = uvec2(gl_FragCoord.xy);
    uint is_2bpp = flags & 1u;
    uint is_pvrt2 = (flags >> 1u) & 1u;
    uint ww = (is_2bpp != 0u) ? 8u : 4u;
    uint hw = ww >> 1u;
    uint x_true = num_x_words * ww;
    uint y_true = num_y_words << 2u;
    uint nx_mask = num_x_words - 1u;
    uint ny_mask = num_y_words - 1u;

    uint wx0 = (((p.x + x_true - hw) >> ((is_2bpp != 0u) ? 3u : 2u))) & nx_mask;
    uint wy0 = ((p.y + y_true - 2u) >> 2u) & ny_mask;
    uint wx1 = (wx0 + 1u) & nx_mask;
    uint wy1 = (wy0 + 1u) & ny_mask;
    uint lx = (p.x + hw) & (ww - 1u);
    uint ly = (p.y + 2u) & 3u;

    uvec2 wP = fetch_word(wx0, wy0);
    uvec2 wQ = fetch_word(wx1, wy0);
    uvec2 wR = fetch_word(wx0, wy1);
    uvec2 wS = fetch_word(wx1, wy1);

    uvec2 own = (lx < hw) ? ((ly < 2u) ? wP : wR) : ((ly < 2u) ? wQ : wS);
    bool hard = (is_pvrt2 != 0u) && ((wP.y & 0x8000u) != 0u);

    if (is_2bpp == 0u && hard && ((own.y & 1u) != 0u)) {
        uint mb = (own.x >> ((((p.y & 3u) << 2u) + (p.x & 3u)) << 1u)) & 3u;
        uint pidx = (lx << 2u) + ly;
        uvec4 out_rgba;
        if (pidx == 0u) {
            uvec4 cPA = expand_color(get_color_a(wP.y, 1u));
            uvec4 cPB = expand_color(get_color_b(wP.y, 1u));
            if (mb == 0u) {
                out_rgba = cPA;
            } else if (mb == 1u) {
                out_rgba = (cPA * 5u + cPB * 3u) >> 3u;
            } else if (mb == 2u) {
                out_rgba = (cPA * 3u + cPB * 5u) >> 3u;
            } else {
                out_rgba = cPB;
            }
        } else {
            uint sel = (PAL_TABLE[pidx] >> (mb * 3u)) & 7u;
            uint w_idx = sel >> 1u;
            uint wc = (w_idx == 0u) ? wP.y : ((w_idx == 1u) ? wQ.y : ((w_idx == 2u) ? wR.y : wS.y));
            out_rgba = expand_color(((sel & 1u) != 0u) ? get_color_b(wc, 1u) : get_color_a(wc, 1u));
        }
        color = out_rgba.r | (out_rgba.g << 8u) | (out_rgba.b << 16u) | (out_rgba.a << 24u);
        return;
    }

    uvec4 cA;
    uvec4 cB;
    if (hard && (is_2bpp == 0u || (lx >= 2u && lx <= 5u))) {
        uint wc;
        if (is_2bpp == 0u) {
            wc = own.y;
        } else {
            wc = (lx < 4u) ? ((ly < 2u) ? wP.y : wQ.y) : ((ly < 2u) ? wR.y : wS.y);
        }
        cA = expand_color(get_color_a(wc, 1u));
        cB = expand_color(get_color_b(wc, 1u));
    } else {
        uint wtP = (ww - lx) * (4u - ly);
        uint wtQ = lx * (4u - ly);
        uint wtR = (ww - lx) * ly;
        uint wtS = lx * ly;

        uvec4 rawA = get_color_a(wP.y, is_pvrt2) * wtP + get_color_a(wQ.y, is_pvrt2) * wtQ + get_color_a(wR.y, is_pvrt2) * wtR + get_color_a(wS.y, is_pvrt2) * wtS;
        uvec4 rawB = get_color_b(wP.y, is_pvrt2) * wtP + get_color_b(wQ.y, is_pvrt2) * wtQ + get_color_b(wR.y, is_pvrt2) * wtR + get_color_b(wS.y, is_pvrt2) * wtS;

        if (is_2bpp != 0u) {
            cA = uvec4((rawA.rgb >> 7u) + (rawA.rgb >> 2u), (rawA.a >> 5u) + (rawA.a >> 1u));
            cB = uvec4((rawB.rgb >> 7u) + (rawB.rgb >> 2u), (rawB.a >> 5u) + (rawB.a >> 1u));
        } else {
            cA = uvec4((rawA.rgb >> 6u) + (rawA.rgb >> 1u), (rawA.a >> 4u) + rawA.a);
            cB = uvec4((rawB.rgb >> 6u) + (rawB.rgb >> 1u), (rawB.a >> 4u) + rawB.a);
        }
    }

    uint mod = 0u;
    bool punchthrough = false;
    if (is_2bpp == 0u) {
        uint mb = (own.x >> ((((p.y & 3u) << 2u) + (p.x & 3u)) << 1u)) & 3u;
        if ((own.y & 1u) != 0u) {
            if (mb == 0u) {
                mod = 0u;
            } else if (mb == 1u) {
                mod = 4u;
            } else if (mb == 2u) {
                mod = 4u;
                punchthrough = true;
            } else {
                mod = 8u;
            }
        } else {
            mod = rep_val0(mb);
        }
    } else {
        uint x_mask = x_true - 1u;
        uint y_mask = y_true - 1u;
        if ((own.y & 1u) == 0u) {
            mod = (((own.x >> ((p.y & 3u) * 8u + (p.x & 7u))) & 1u) != 0u) ? 8u : 0u;
        } else if (((p.x ^ p.y) & 1u) == 0u) {
            mod = stored_mod_2bpp(p.x, p.y, x_mask, y_mask);
        } else if ((own.x & 1u) == 0u) {
            uint sum = stored_mod_2bpp(p.x, p.y - 1u, x_mask, y_mask)
                + stored_mod_2bpp(p.x, p.y + 1u, x_mask, y_mask)
                + stored_mod_2bpp(p.x - 1u, p.y, x_mask, y_mask)
                + stored_mod_2bpp(p.x + 1u, p.y, x_mask, y_mask);
            mod = (sum + 2u) >> 2u;
        } else if ((own.x & (1u << 20u)) != 0u) {
            uint sum = stored_mod_2bpp(p.x, p.y - 1u, x_mask, y_mask)
                + stored_mod_2bpp(p.x, p.y + 1u, x_mask, y_mask);
            mod = (sum + 1u) >> 1u;
        } else {
            uint sum = stored_mod_2bpp(p.x - 1u, p.y, x_mask, y_mask)
                + stored_mod_2bpp(p.x + 1u, p.y, x_mask, y_mask);
            mod = (sum + 1u) >> 1u;
        }
    }

    uvec4 out_rgba = (cA * (8u - mod) + cB * mod) >> 3u;
    if (punchthrough)
        out_rgba.a = 0u;
    color = out_rgba.r | (out_rgba.g << 8u) | (out_rgba.b << 16u) | (out_rgba.a << 24u);
}
)";
    load_builtin(pvrt_fragment, "pvrt.frag", pvrt_source, DkStage_Fragment);
    return load_builtin(mask_test_shader, "mask_test.frag", mask_test_source, DkStage_Fragment) && loaded;
}

void ShaderCache::open_pack() {
    // one for each executable of a game
    const fs::path &game_folder = state.shaders_path;
    game_pack.open(state.cache_path / PACK_FOLDER / game_folder.parent_path().filename() / game_folder.filename() / pack_file_name());
}

void ShaderCache::cleanup() {
    {
        const std::lock_guard<std::mutex> lock(jobs_mutex);
        stop_compiler = true;
    }
    jobs_ready.notify_all();
    for (size_t i = 0; i < compiler_threads_started; i++)
        pthread_join(compiler_threads[i].thread, nullptr);
    compiler_threads_started = 0;
    jobs.clear();
    pending = 0;
    remember_seen_programs();

    builtin_pack.close();
    game_pack.close();

    pipelines.clear();
    vertex_inputs.clear();
    shaders.clear();

    if (capture_cmd)
        dkCmdBufDestroy(capture_cmd);
    capture_cmd = nullptr;
    capture_memory.destroy();
    for (Block &block : code_blocks)
        block.destroy();
    code_blocks.clear();
    code_offset = 0;
}

void ShaderCache::set_async_compilation(bool enable) {
    use_async_compilation = enable;
}

static bool validate_shader_binary(const uint8_t *dksh, size_t size, DkshHeader &header) {
    if (!dksh || size < sizeof(header) || size > MAX_SHADER_SIZE)
        return false;
    memcpy(&header, dksh, sizeof(header));
    if (header.magic != DKSH_MAGIC || header.control_size > size || header.code_size > size - header.control_size
        || header.program_count == 0 || header.programs_offset > header.control_size
        || sizeof(DkshProgram) > header.control_size - header.programs_offset) {
        LOG_ERROR("Invalid shader binary");
        return false;
    }
    DkshProgram program;
    memcpy(&program, dksh + header.programs_offset, sizeof(program));
    if (program.scratch_size > PER_WARP_SCRATCH_SIZE) {
        LOG_ERROR("A shader needs {} bytes of scratch memory, the queue has {}", program.scratch_size, PER_WARP_SCRATCH_SIZE);
        return false;
    }
    const uint32_t code_size = align(header.code_size, static_cast<uint32_t>(DK_SHADER_CODE_ALIGNMENT));
    const uint32_t usable = CODE_BLOCK_SIZE - DK_SHADER_CODE_UNUSABLE_SIZE;
    return code_size <= usable;
}

bool ShaderCache::create_shader(Shader &shader, const uint8_t *dksh, size_t size, uint32_t clip_distances) {
    DkshHeader header;
    if (!validate_shader_binary(dksh, size, header))
        return false;

    const std::lock_guard<std::mutex> lock(code_mutex);
    const uint32_t code_size = align(header.code_size, static_cast<uint32_t>(DK_SHADER_CODE_ALIGNMENT));
    const uint32_t usable = CODE_BLOCK_SIZE - DK_SHADER_CODE_UNUSABLE_SIZE;
    if (code_blocks.empty() || code_offset + code_size > usable) {
        Block block;
        if (!block.create(state.device, CODE_BLOCK_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code))
            return false;
        code_blocks.push_back(block);
        code_offset = 0;
    }

    Block &block = code_blocks.back();
    memcpy(block.cpu + code_offset, dksh + header.control_size, header.code_size);

    DkShaderMaker maker;
    dkShaderMakerDefaults(&maker, block.handle, code_offset);
    maker.control = dksh;
    dkShaderInitialize(&shader.handle, &maker);
    code_offset += code_size;
    if (!dkShaderIsValid(&shader.handle))
        return false;

    shader.clip_distances = clip_distances;
    return true;
}

using CompileFunction = decltype(&UamCompileGlslDistances);
#ifdef __SWITCH2__
constexpr std::array<CompileFunction, COMPILER_THREADS> compilers = { UamCompileGlslDistances };
#else
constexpr std::array<CompileFunction, COMPILER_THREADS> compilers = { UamCompileGlslDistances, UamCompileGlslDistances2, UamCompileGlslDistances3 };
#endif

bool ShaderCache::compile_glsl(Shader *shader, Pack &pack, const std::string &name, const std::string &glsl, DkStage stage, size_t compiler, uint32_t prepared_for) {
    size_t size = 0;
    char *log = nullptr;
    unsigned clip_distances = 0;
    unsigned cull_distances = 0;
    void *const dksh = compilers[compiler](glsl.c_str(), static_cast<int>(stage), &size, &log, &clip_distances, &cull_distances);
    if (log && log[0] != '\0' && (!dksh || state.shader_debug_dump))
        LOG_ERROR("Shader compiler output for {}:\n{}", name, log);
    free(log);
    if (((!dksh && shader) || state.shader_debug_dump) && !state.shaders_log_path.empty()) {
        std::error_code error;
        fs::create_directories(state.shaders_log_path, error);
        std::ofstream(state.shaders_log_path / (name + ".glsl"), std::ios::binary) << glsl;
    }
    if (!dksh) {
        LOG_ERROR("Could not compile the shader {}", name);
        return false;
    }

    DkshHeader header;
    const bool created = shader ? create_shader(*shader, static_cast<const uint8_t *>(dksh), size, clip_distances)
                                : validate_shader_binary(static_cast<const uint8_t *>(dksh), size, header);
    if (created)
        pack.write(name, static_cast<const uint8_t *>(dksh), size, clip_distances | prepared_for);
    free(dksh);
    return created;
}

bool ShaderCache::load_shader(Shader &shader, Pack &pack, const std::string &name) {
    const auto entry = pack.find(name);
    std::vector<uint8_t> dksh;
    return entry && pack.read(*entry, dksh) && create_shader(shader, dksh.data(), dksh.size(), entry->info);
}

bool ShaderCache::load_prepared_shader(Shader &shader, const SceGxmProgram &program, const shader::Hints &hints) {
    const auto entry = game_pack.find(get_prepared_name(program));
    if (!entry)
        return false;

    if (program.is_fragment() && is_translated_for_target(hints))
        return false;
    if (!(entry->info & PREPARED_ANY_OUTPUT) && shader::get_native_output_type(program, hints.output_register_format) != program.get_fragment_output_type())
        return false;
    if (!(entry->info & PREPARED_ANY_TEXTURE)) {
        const auto textures_used = gxp::get_textures_used(program);
        for (size_t i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++) {
            const SceGxmTextureFormat format = program.is_fragment() ? hints.fragment_textures[i] : hints.vertex_textures[i];
            if (textures_used[i]
                && (shader::get_texture_component_type(format) != shader::get_texture_component_type(SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR)
                    || shader::get_texture_component_count(format) != shader::get_texture_component_count(SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR)))
                return false;
        }
    }

    std::vector<uint8_t> dksh;
    return game_pack.read(*entry, dksh) && create_shader(shader, dksh.data(), dksh.size(), entry->info & PREPARED_CLIP_DISTANCES);
}

bool ShaderCache::load_builtin(Shader &shader, const std::string &name, const std::string &glsl, DkStage stage) {
    const std::string keyed_name = fmt::format("{}-{:016x}", name, XXH3_64bits(glsl.data(), glsl.size()));
    const bool loaded = load_shader(shader, builtin_pack, keyed_name) || compile_glsl(&shader, builtin_pack, keyed_name, glsl, stage, 0);
    builtin_pack.flush(true);
    shader.status.store(loaded ? ShaderStatus::Ready : ShaderStatus::Failed, std::memory_order_release);
    return loaded;
}

std::string ShaderCache::translate(const Job &job, const shader::Hints &hints) const {
    const SceGxmProgram &program = *reinterpret_cast<const SceGxmProgram *>(job.program.data());
    const bool maskupdate = (job.key.variant & FRAG_SPEC_MASKUPDATE) != 0;
    FeatureState features = state.features;
    features.preserve_f16_nan_as_u16 = (job.key.variant & FRAG_SPEC_RAW_COLOR) != 0;
    std::string glsl = shader::convert_gxp(program, hex_string(job.key.hash), features, shader::Target::GLSLDeko3D, hints, maskupdate).glsl;
    if (!job.is_vertex) {
        // specialization constants are macros here, which compiles the unused paths out
        std::string defines;
        for (const uint32_t id : { shader::SURFACE_CAST_SPECIALIZATION_ID, shader::SURFACE_FILTER_SPECIALIZATION_ID, shader::MASK_TEST_SPECIALIZATION_ID })
            defines += fmt::format("#define SPIRV_CROSS_CONSTANT_ID_{} {}\n", id, (job.key.variant & (1U << id)) ? "true" : "false");
        const size_t version_end = glsl.find('\n');
        if (version_end != std::string::npos)
            glsl.insert(version_end + 1, defines);
    }
    return glsl;
}

void ShaderCache::compile(Job &job, const size_t compiler) {
    job.hints.attributes = &job.attributes;
    shader::usse::set_translation_deadline(job.deadline);

    bool compiled = false;
    try {
        if (!job.shader) {
            job.prepared.set_value(compile_prepared(job, compiler));
            return;
        }
        const std::string glsl = translate(job, job.hints);
        compiled = !glsl.empty() && compile_glsl(job.shader, game_pack, get_shader_name(job.is_vertex, job.key), glsl, job.is_vertex ? DkStage_Vertex : DkStage_Fragment, compiler);
    } catch (const std::exception &error) {
        if (!job.shader) {
            job.prepared.set_exception(std::current_exception());
            return;
        }
        LOG_ERROR("Could not translate the shader {}: {}", hex_string(job.key.hash), error.what());
    }

    if (compiled) {
        state.shaders_count_compiled.fetch_add(1, std::memory_order_relaxed);
        const std::lock_guard<std::mutex> lock(seen_mutex);
        seen_programs.push_back(std::move(job.program));
    }
    job.shader->status.store(compiled ? ShaderStatus::Ready : ShaderStatus::Failed, std::memory_order_release);
}

bool ShaderCache::compile_prepared(const Job &job, const size_t compiler) {
    const SceGxmProgram &program = *reinterpret_cast<const SceGxmProgram *>(job.program.data());
    const std::string glsl = translate(job, job.hints);
    if (glsl.empty())
        return false;

    // most programs are translated the same for every texture and output format
    const auto is_same_for = [&](uint32_t others) {
        shader::Hints hints = job.hints;
        if (others & PREPARED_ANY_TEXTURE) {
            std::ranges::fill(hints.vertex_textures, SCE_GXM_TEXTURE_FORMAT_F32_R);
            std::ranges::fill(hints.fragment_textures, SCE_GXM_TEXTURE_FORMAT_F32_R);
        }
        if (others & PREPARED_ANY_OUTPUT)
            hints.output_register_format = program.get_fragment_output_type() == SCE_GXM_PARAMETER_TYPE_U8 ? SCE_GXM_OUTPUT_REGISTER_FORMAT_FLOAT2 : SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4;
        return translate(job, hints) == glsl;
    };
    const uint32_t to_check = (gxp::get_textures_used(program).any() ? PREPARED_ANY_TEXTURE : 0)
        | (program.is_fragment() && program.is_native_color() ? PREPARED_ANY_OUTPUT : 0);
    uint32_t prepared_for = PREPARED_ANY_TEXTURE | PREPARED_ANY_OUTPUT;
    if (to_check && !is_same_for(to_check)) {
        prepared_for &= ~to_check;
        if (to_check == (PREPARED_ANY_TEXTURE | PREPARED_ANY_OUTPUT))
            prepared_for |= is_same_for(PREPARED_ANY_TEXTURE) ? PREPARED_ANY_TEXTURE : is_same_for(PREPARED_ANY_OUTPUT) ? PREPARED_ANY_OUTPUT : 0;
    }
    return compile_glsl(nullptr, game_pack, get_prepared_name(program), glsl, job.is_vertex ? DkStage_Vertex : DkStage_Fragment, compiler, prepared_for);
}

void ShaderCache::remember_seen_programs() {
    std::vector<std::vector<uint32_t>> seen;
    {
        const std::lock_guard<std::mutex> lock(seen_mutex);
        seen.swap(seen_programs);
    }
    std::vector<const SceGxmProgram *> programs;
    for (const std::vector<uint32_t> &program : seen)
        programs.push_back(reinterpret_cast<const SceGxmProgram *>(program.data()));
    if (!programs.empty())
        renderer::remember_programs(state.shaders_path, programs);
}

void ShaderCache::compiler_loop(const size_t compiler) {
    if (compiler == 0) {
        switch_allow_helper_core("shader compiler thread");
    } else {
        // below the threads of the game and on their cores, as the render thread needs the fourth one
        switch_pin_to_app_cores("shader compiler thread");
        svcSetThreadPriority(CUR_THREAD_HANDLE, 63);
    }

    // the first compile also builds the tables of the compiler
    {
        size_t size = 0;
        char *log = nullptr;
        free(compilers[compiler]("#version 460\nvoid main() { gl_Position = vec4(0.0); }\n", static_cast<int>(DkStage_Vertex), &size, &log, nullptr, nullptr));
        free(log);
    }
    // A compile makes tens of thousands of small allocations
    private_heap::ThreadHeap heap;

    while (true) {
        std::unique_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lock(jobs_mutex);
            if (jobs.empty()) {
                lock.unlock();
                heap.trim(true);
                lock.lock();
            }
            jobs_ready.wait(lock, [this] { return stop_compiler || !jobs.empty(); });
            if (stop_compiler)
                return;
            // what the current frame needs goes first
            const auto next = std::ranges::max_element(jobs, {}, [](const std::unique_ptr<Job> &queued) { return queued->shader ? queued->shader->wanted.load(std::memory_order_relaxed) : 0; });
            job = std::move(*next);
            jobs.erase(next);
        }
        compile(*job, compiler);
        job.reset();
        {
            // the lists outlive the heap
            private_heap::Heap *const compiler_heap = private_heap::use(nullptr);
            const bool is_last = pending.fetch_sub(1, std::memory_order_relaxed) == 1;
            game_pack.flush(is_last);
            if (is_last)
                remember_seen_programs();
            private_heap::use(compiler_heap);
        }
        heap.trim(false);
    }
}

void ShaderCache::queue_job(std::unique_ptr<Job> job) {
    pending.fetch_add(1, std::memory_order_relaxed);
    {
        const std::lock_guard<std::mutex> lock(jobs_mutex);
        jobs.push_back(std::move(job));
    }
    jobs_ready.notify_one();
}

bool ShaderCache::prepare_shader(const SceGxmProgram &program) {
    if (program.is_vertex()) {
        // stripped, so that its translation depends on the attributes
        shader::usse::AttributeInformationMap attributes;
        shader::usse::get_attribute_informations(program, attributes);
        if (attributes.empty() && program.primary_reg_count != 0)
            return false;
    } else if (program.has_no_effect()) {
        return false;
    }
    if (game_pack.find(get_prepared_name(program)))
        return true;

    auto job = std::make_unique<Job>();
    job->key = { sha256(&program, program.size), 0 };
    job->is_vertex = program.is_vertex();
    job->program = copy_program(program);
    job->hints = {};
    job->hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    std::ranges::fill(job->hints.vertex_textures, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    std::ranges::fill(job->hints.fragment_textures, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    std::future<bool> prepared = job->prepared.get_future();
    queue_job(std::move(job));

    // uam does not stop, but who waits for it can
    while (prepared.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready)
        shader::usse::check_translation_deadline();
    return prepared.get();
}

bool ShaderCache::is_prepared(const std::string &signature) {
    return game_pack.find("prepared " + signature).has_value();
}

void ShaderCache::set_prepared(const std::string &signature) {
    const uint8_t done = 1;
    game_pack.write("prepared " + signature, &done, sizeof(done), 0);
    game_pack.flush(true);
}

Shader *ShaderCache::retrieve_shader(const ShaderKey &key, bool is_vertex, const SceGxmProgram *program, const shader::Hints &hints, bool allow_async, bool urgent) {
    Shader &shader = shaders.try_emplace(key).first->second;
    ShaderStatus status = shader.status.load(std::memory_order_acquire);
    if (status == ShaderStatus::Ready)
        return &shader;
    if (status == ShaderStatus::Failed)
        return nullptr;

    const bool async = allow_async && use_async_compilation;
    shader.wanted.store(state.frame_timestamp | ((urgent || !async) ? SHADER_URGENT : (shader.wanted.load(std::memory_order_relaxed) & SHADER_URGENT)), std::memory_order_relaxed);

    if (status == ShaderStatus::Unknown) {
        // compiled in an earlier session, or before the game started
        if (load_shader(shader, game_pack, get_shader_name(is_vertex, key))
            || (use_prepared_shaders && key.variant == 0 && load_prepared_shader(shader, *program, hints))) {
            shader.status.store(ShaderStatus::Ready, std::memory_order_release);
            return &shader;
        }

        auto job = std::make_unique<Job>();
        job->shader = &shader;
        job->key = key;
        job->is_vertex = is_vertex;
        job->program = copy_program(*program);
        job->hints = hints;
        if (hints.attributes)
            job->attributes = *hints.attributes;

        shader.status.store(ShaderStatus::Queued, std::memory_order_release);
        queue_job(std::move(job));
    }

    if (async)
        return nullptr;

    while ((status = shader.status.load(std::memory_order_acquire)) == ShaderStatus::Queued) {
        if (state.render_abort.load(std::memory_order_relaxed))
            return nullptr;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return status == ShaderStatus::Ready ? &shader : nullptr;
}

const VertexInput &ShaderCache::vertex_input(const SceGxmVertexProgram &vertex_program) {
    // key_hash only covers the attributes and the streams
    const Sha256Hash &program_hash = vertex_program.renderer_data->hash;
    const auto [it, inserted] = vertex_inputs.try_emplace(vertex_program.key_hash ^ XXH3_64bits(program_hash.data(), program_hash.size()));
    VertexInput &input = it->second;
    if (!inserted)
        return input;

    // attributes the program does not read have a constant value
    for (DkVtxAttribState &attribute : input.attributes)
        attribute = DkVtxAttribState{ 0, 1, 0, DkVtxAttribSize_1x32, DkVtxAttribType_Float, 0 };

    const VertexProgram &data = *vertex_program.renderer_data;
    std::array<int, SCE_GXM_MAX_VERTEX_STREAMS> stream_buffer;
    stream_buffer.fill(-1);

    const auto add_buffer = [&](uint32_t stream_index, uint32_t offset) -> int {
        if (input.buffer_count == DK_MAX_VERTEX_BUFFERS)
            return -1;
        const SceGxmVertexStream &stream = vertex_program.streams[stream_index];
        const uint32_t buffer = input.buffer_count++;
        input.buffers[buffer] = { stream.stride, gxm::is_stream_instancing(SceGxmIndexSource(stream.indexSource)) ? 1U : 0U };
        input.buffer_stream[buffer] = static_cast<uint8_t>(stream_index);
        input.buffer_offset[buffer] = offset;
        return static_cast<int>(buffer);
    };

    for (const SceGxmVertexAttribute &attribute : vertex_program.attributes) {
        const auto info_it = data.attribute_infos.find(attribute.regIndex);
        if (info_it == data.attribute_infos.end())
            continue;
        if (attribute.streamIndex >= vertex_program.streams.size() || attribute.streamIndex >= SCE_GXM_MAX_VERTEX_STREAMS) {
            LOG_ERROR_ONCE("Invalid vertex stream index {}", attribute.streamIndex);
            continue;
        }
        const shader::usse::AttributeInformation &info = info_it->second;

        SceGxmAttributeFormat attribute_format = static_cast<SceGxmAttributeFormat>(attribute.format);
        uint32_t component_count = attribute.componentCount;
        // these 2 values are only used when a matrix is used as a vertex attribute
        uint32_t array_size = 1;
        uint32_t array_element_size = 0;
        VertexAttribFormat format;
        if (info.regformat) {
            // use the data from the shader itself
            component_count = info.component_count;
            switch (info.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8:
            case SCE_GXM_PARAMETER_TYPE_S8:
            case SCE_GXM_PARAMETER_TYPE_C10:
                attribute_format = SCE_GXM_ATTRIBUTE_FORMAT_U8;
                break;
            case SCE_GXM_PARAMETER_TYPE_U16:
            case SCE_GXM_PARAMETER_TYPE_S16:
            case SCE_GXM_PARAMETER_TYPE_F16:
                attribute_format = SCE_GXM_ATTRIBUTE_FORMAT_U16;
                break;
            default:
                // U32 format
                attribute_format = SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED;
                break;
            }

            if (info.gxm_type == SCE_GXM_PARAMETER_TYPE_C10)
                // this is 10-bit and not 8-bit
                component_count = (component_count * 10 + 7) / 8;

            if (component_count > 4) {
                // a matrix is used as an attribute, pack everything into an array of vec4
                array_size = (component_count + 3) / 4;
                array_element_size = 4 * static_cast<uint32_t>(gxm::attribute_format_size(attribute_format));
                component_count = 4;
            }

            // regformat attributes are int32
            format = translate_attribute_format(attribute_format, component_count, true, false);
        } else {
            format = translate_attribute_format(attribute_format, component_count, info.is_integer, info.is_signed);
        }

        const uint32_t component_size = static_cast<uint32_t>(gxm::attribute_format_size(attribute_format));
        const uint32_t record_end = attribute.offset + (array_size - 1) * array_element_size + component_count * component_size;
        input.stream_record_size[attribute.streamIndex] = std::max(input.stream_record_size[attribute.streamIndex], record_end);
        input.used_streams |= 1U << attribute.streamIndex;
        input.stream_count = std::max<uint32_t>(input.stream_count, attribute.streamIndex + 1U);

        for (uint32_t element = 0; element < array_size; element++) {
            const uint32_t location = info.location + element;
            const uint32_t offset = attribute.offset + element * array_element_size;
            if (location >= DK_MAX_VERTEX_ATTRIBS)
                break;

            // the offset field has 14 bits, the stream is bound once more for what is further
            int buffer;
            uint32_t offset_in_buffer = offset;
            if (offset < (1U << 14)) {
                if (stream_buffer[attribute.streamIndex] < 0)
                    stream_buffer[attribute.streamIndex] = add_buffer(attribute.streamIndex, 0);
                buffer = stream_buffer[attribute.streamIndex];
            } else {
                buffer = add_buffer(attribute.streamIndex, offset);
                offset_in_buffer = 0;
            }
            if (buffer < 0) {
                LOG_ERROR_ONCE("A vertex program reads more vertex buffers than there are");
                continue;
            }

            input.attributes[location] = DkVtxAttribState{ static_cast<uint32_t>(buffer), 0, offset_in_buffer, format.size, format.type, 0 };
            input.attribute_count = std::max(input.attribute_count, location + 1);
        }
    }

    return input;
}

void ShaderCache::build_pipeline(Pipeline &pipeline, DKContext &context, MemState &mem) {
    const GxmRecordState &record = context.record;
    const SceGxmFragmentProgram &fragment_gxm = *record.fragment_program.get(mem);
    const SceGxmVertexProgram &vertex_gxm = *record.vertex_program.get(mem);
    const DKFragmentProgram &fragment_program = *static_cast<const DKFragmentProgram *>(fragment_gxm.renderer_data.get());
    const SceGxmProgram &fragment_gxp = *fragment_gxm.program.get(mem);

    const bool maskupdate = fragment_gxm.is_maskupdate;
    const bool is_fragment_disabled = !maskupdate && (record.front_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED || fragment_gxp.has_no_effect());
    const bool two_sided = record.two_sided == SCE_GXM_TWO_SIDED_ENABLED;

    pipeline.input = vertex_input(vertex_gxm);
    pipeline.reads_color = !maskupdate && !is_fragment_disabled && fragment_gxp.is_frag_color_used();

    DkRasterizerState rasterizer;
    dkRasterizerStateDefaults(&rasterizer);
    // the Vita has no near and far planes: depth is clamped, and the shader clips with its own distances
    rasterizer.depthClampEnable = state.features.support_clip_distance;
    rasterizer.polygonModeFront = rasterizer.polygonModeBack = translate_polygon_mode(record.front_polygon_mode);
    rasterizer.cullMode = translate_cull_mode(record.viewport_flat ? SCE_GXM_CULL_NONE : record.cull_mode);
    rasterizer.frontFace = DkFrontFace_CW;
    rasterizer.provokingVertex = DkProvokingVertex_First;
    rasterizer.depthBiasEnableMask = maskupdate ? 0 : DkPolygonFlag_All;

    // depth and stencil tests are always enabled on the ps vita as there is almost no cost in doing so
    // on a tiled renderer
    DkDepthStencilState depth_stencil;
    dkDepthStencilStateDefaults(&depth_stencil);
    depth_stencil.depthTestEnable = !maskupdate;
    depth_stencil.depthWriteEnable = !maskupdate && record.front_depth_write_mode == SCE_GXM_DEPTH_WRITE_ENABLED;
    depth_stencil.depthCompareOp = translate_depth_func(record.front_depth_func);
    depth_stencil.stencilTestEnable = !maskupdate;
    const GxmStencilStateOp &front = record.front_stencil_state_op;
    const GxmStencilStateOp &back = two_sided ? record.back_stencil_state_op : record.front_stencil_state_op;
    depth_stencil.stencilFrontFailOp = translate_stencil_op(front.stencil_fail);
    depth_stencil.stencilFrontPassOp = translate_stencil_op(front.depth_pass);
    depth_stencil.stencilFrontDepthFailOp = translate_stencil_op(front.depth_fail);
    depth_stencil.stencilFrontCompareOp = translate_stencil_func(front.func);
    depth_stencil.stencilBackFailOp = translate_stencil_op(back.stencil_fail);
    depth_stencil.stencilBackPassOp = translate_stencil_op(back.depth_pass);
    depth_stencil.stencilBackDepthFailOp = translate_stencil_op(back.depth_fail);
    depth_stencil.stencilBackCompareOp = translate_stencil_func(back.func);

    DkColorState color;
    dkColorStateDefaults(&color);
    DkColorWriteState color_write;
    dkColorWriteStateDefaults(&color_write);
    DkBlendState blend = fragment_program.blending;

    const bool frag_has_no_output = static_cast<bool>(fragment_gxp.program_flags & SCE_GXM_PROGRAM_FLAG_OUTPUT_UNDEFINED);
    if (maskupdate) {
        dkColorWriteStateSetMask(&color_write, 0, DkColorMask_RGBA);
    } else if (is_fragment_disabled || frag_has_no_output || record.skip_color_output) {
        // The write mask must be empty as the lack of a fragment shader results in undefined values
        // (or nothing can observe the color, in which case the fragment shader can be skipped)
        dkColorWriteStateSetMask(&color_write, 0, 0);
    } else {
        dkColorStateSetBlendEnable(&color, 0, fragment_program.blend_enable);
        dkColorWriteStateSetMask(&color_write, 0, fragment_program.color_mask);
    }

    pipeline.words.resize(MAX_PIPELINE_WORDS);
    dkCmdBufBeginCaptureCmds(capture_cmd, pipeline.words.data(), MAX_PIPELINE_WORDS);
    dkCmdBufBindRasterizerState(capture_cmd, &rasterizer);
    dkCmdBufBindColorState(capture_cmd, &color);
    dkCmdBufBindColorWriteState(capture_cmd, &color_write);
    dkCmdBufBindBlendStates(capture_cmd, 0, &blend, 1);
    dkCmdBufBindDepthStencilState(capture_cmd, &depth_stencil);
    dkCmdBufBindVtxAttribState(capture_cmd, pipeline.input.attributes.data(), pipeline.input.attribute_count);
    dkCmdBufBindVtxBufferState(capture_cmd, pipeline.input.buffers.data(), pipeline.input.buffer_count);
    pipeline.words.resize(dkCmdBufEndCaptureCmds(capture_cmd));
}

const Pipeline *ShaderCache::retrieve_pipeline(DKContext &context, SceGxmPrimitiveType type, bool consider_for_async, MemState &mem) {
    update_shader_hashes(context, mem);

    const GxmRecordState &record = context.record;
    uint64_t key = hash_pipeline_record(record);

    SceGxmFragmentProgram &fragment_gxm = *record.fragment_program.get(mem);
    const DKFragmentProgram &fragment_program = *static_cast<const DKFragmentProgram *>(fragment_gxm.renderer_data.get());
    key ^= fragment_program.blending_hash;

    // the cast paths are specialized out when no sampled unit holds a cast
    const uint32_t textures_used = static_cast<uint32_t>(fragment_program.textures_used.to_ulong());
    const uint32_t cast_units = context.curr_frag_ublock.cast_sampler_bits | context.curr_frag_ublock.cast_phase_bits | context.curr_frag_ublock.raw_cast_bits;
    uint32_t variant = 0;
    if ((cast_units & textures_used) != 0) {
        variant |= FRAG_SPEC_CASTS;
        key ^= 0xC2B2AE3D27D4EB4Full;
    }
    // and so is the filter when no sampled unit holds an upscaled surface
    if ((context.curr_frag_ublock.base_block.surface_mask & textures_used) != 0) {
        variant |= FRAG_SPEC_SURFACE_FILTER;
        key ^= 0x165667B19E3779F9ull;
    }
    // and the mask test, which costs a texture read and the early depth test, while the mask accepts every pixel
    const bool maskupdate = fragment_gxm.is_maskupdate;
    if (state.features.use_mask_bit && !maskupdate && context.render_target->mask_may_reject) {
        variant |= FRAG_SPEC_MASK_TEST;
        key ^= 0x85EBCA77C2B2AE63ull;
    }
    // a float target does not keep the bits of halves that hold other data, but blending needs it
    if (context.current_raw_color_slot != BLANK_IMAGE_SLOT && !fragment_program.blend_enable) {
        variant |= FRAG_SPEC_RAW_COLOR;
        key ^= 0x27D4EB2F165667C5ull;
    }
    if (maskupdate)
        variant = FRAG_SPEC_MASKUPDATE;

    // add the hash of the attribute and stream layout
    SceGxmVertexProgram &vertex_gxm = *record.vertex_program.get(mem);
    key ^= vertex_gxm.key_hash;

    const auto [it, inserted] = pipelines.try_emplace(key);
    Pipeline &pipeline = it->second;
    if (inserted) {
        build_pipeline(pipeline, context, mem);
        pipeline.raw_color = (variant & FRAG_SPEC_RAW_COLOR) != 0;
    }

    if (pipeline.ready)
        return &pipeline;

    // update the shader hints
    context.shader_hints.color_format = record.color_surface.colorFormat;
    context.shader_hints.output_register_format = fragment_program.output_register_format;
    context.shader_hints.attributes = &vertex_gxm.attributes;

    const SceGxmProgram *const vertex_gxp = vertex_gxm.program.get(mem);
    const SceGxmProgram *const fragment_gxp = fragment_gxm.program.get(mem);
    const bool is_fragment_disabled = !maskupdate && (record.front_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED || fragment_gxp->has_no_effect());
    // a skipped draw shows later, a skipped mask update stays wrong
    const bool allow_async = consider_for_async && !maskupdate;
    // other draws can read what the program stores
    const bool urgent = may_store_to_memory(record, mem);

    pipeline.vertex = retrieve_shader({ vertex_shader_key(record.vertex_program_hash, vertex_gxm, vertex_gxp), 0 }, true, vertex_gxp, context.shader_hints, allow_async, urgent);
    bool ready = pipeline.vertex != nullptr;
    if (is_fragment_disabled) {
        // depth-only draws still need the mask test before depth/stencil updates
        pipeline.fragment = (variant & FRAG_SPEC_MASK_TEST) ? &mask_test_shader : nullptr;
    } else {
        pipeline.fragment = retrieve_shader({ fragment_shader_key(record.fragment_program_hash, fragment_gxp, context.shader_hints), variant }, false, fragment_gxp, context.shader_hints, allow_async, urgent);
        ready = ready && pipeline.fragment != nullptr;
    }

    pipeline.ready = ready;
    return ready ? &pipeline : nullptr;
}

void bind_pipeline(DKState &state, const Pipeline &pipeline) {
    const DkCmdBuf cmd = state.cmd;
    dkCmdBufReplayCmds(cmd, pipeline.words.data(), static_cast<uint32_t>(pipeline.words.size()));

    const DkShader *shaders[2] = { &pipeline.vertex->handle, pipeline.fragment ? &pipeline.fragment->handle : nullptr };
    dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shaders, pipeline.fragment ? 2 : 1);

    dkCmdBufSetClipDistances(cmd, (1U << std::min(pipeline.vertex->clip_distances, 8U)) - 1, 0);
}

} // namespace renderer::deko3d
