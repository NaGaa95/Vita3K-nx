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

#include <renderer/shaders.h>

#include <renderer/vulkan/state.h>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <renderer/color_store.h>
#include <renderer/state.h>
#include <renderer/types.h>
#include <shader/gxp_parser.h>
#include <shader/spirv_recompiler.h>
#include <util/fs.h>
#include <util/hash.h>
#include <util/log.h>

#include <string>
#include <util/fs_remove.h>
#include <util/switch_storage.h>
#include <util/switch_thread.h>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <unistd.h>

#ifdef __SWITCH__
#include <map>
#include <set>
#include <unordered_set>
#endif

namespace renderer {

// The keys of all base formats (bits 24 to 28 and 31) and swizzles (bits 12 to 14), then the ones of replaced textures (bit 0)
static const auto TEXTURE_KEYS = []() {
    const auto make_key = [](SceGxmTextureFormat format) -> uint8_t {
        // how a sample becomes its low byte depends on the sign and the swizzle, which say the type and count too
        if (shader::has_low_byte_halves(format))
            return static_cast<uint8_t>(0x80 | (gxm::get_base_format(format) == SCE_GXM_TEXTURE_BASE_FORMAT_S16 ? 8 : 0) | (format & SCE_GXM_TEXTURE_SWIZZLE_MASK) >> 12);
        return static_cast<uint8_t>(shader::get_texture_component_type(format)) << 3 | shader::get_texture_component_count(format);
    };
    std::array<uint8_t, 1024> keys;
    for (uint32_t i = 0; i < keys.size(); i++) {
        const auto format = static_cast<SceGxmTextureFormat>((i >> 8 & 1) << 31 | (i >> 3 & 0x1F) << 24 | (i & 7) << 12 | (i >> 9 ? shader::REPLACED_TEXTURE : 0));
        keys[i] = make_key(format) ^ make_key(SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    }
    return keys;
}();

// What the translation of a program depends on in the format of a texture, 0 for four 8 bit components, which most have.
// Every lookup of a pipeline needs it for each texture.
static uint8_t get_texture_key(SceGxmTextureFormat format) {
    const uint32_t bits = format;
    return TEXTURE_KEYS[(bits & shader::REPLACED_TEXTURE) << 9 | (bits >> 31) << 8 | (bits >> 24 & 0x1F) << 3 | (bits >> 12 & 7)];
}

// The hash of the shader translated from a program for its textures. Each texture changes a byte of its own.
static Sha256Hash get_shader_hash(const Sha256Hash &program_hash, const SceGxmTextureFormat *textures, const TextureInfo &textures_used) {
    Sha256Hash hash = program_hash;
    for (uint32_t used = static_cast<uint32_t>(textures_used.to_ulong()); used != 0; used &= used - 1) {
        const int i = std::countr_zero(used);
        hash[i] ^= get_texture_key(textures[i]);
    }
    return hash;
}

// The shader of a program that reads its surface declares the format of the image. The key of U8U8U8U8 is 0.
static uint8_t get_surface_key(const SceGxmProgram &program, SceGxmColorFormat format) {
    if (!program.is_frag_color_used())
        return 0;
    const uint32_t base_format = gxm::get_base_format(format);
    return static_cast<uint8_t>((base_format >> 28) | ((base_format >> 23) & 3) << 4);
}

void update_shader_hashes(Context &context, const MemState &mem, const FeatureState &features) {
    const ShaderProgram &vertex = *context.record.vertex_program.get(mem)->renderer_data;
    const SceGxmFragmentProgram &fragment_program = *context.record.fragment_program.get(mem);
    const ShaderProgram &fragment = *fragment_program.renderer_data;
    context.shader_hints.color_format = static_cast<SceGxmColorFormat>(get_image_format(context.record.color_surface.colorFormat));
    context.record.vertex_program_hash = get_shader_hash(vertex.hash, context.shader_hints.vertex_textures, vertex.textures_used);
    context.record.fragment_program_hash = get_shader_hash(fragment.hash, context.shader_hints.fragment_textures, fragment.textures_used);
    if (features.should_use_shader_interlock() && !features.support_unknown_format)
        context.record.fragment_program_hash[SCE_GXM_MAX_TEXTURE_UNITS + 1] ^= get_surface_key(*fragment_program.program.get(mem), context.shader_hints.color_format);
}

bool needs_other_shaders(SceGxmTextureFormat format, SceGxmTextureFormat other) {
    return get_texture_key(format) != get_texture_key(other);
}

Sha256Hash get_depth_variant_hash(const Sha256Hash &hash, bool replacement) {
    Sha256Hash variant = hash;
    // The textures change the bytes before this one, and the format of the surface the next one
    variant[SCE_GXM_MAX_TEXTURE_UNITS] ^= replacement ? 1 : 0;
    return variant;
}

#ifdef __SWITCH__
class ShaderCacheIndex {
    struct Directory {
        std::unordered_set<fs::path::string_type> files;
        bool scanned = false;
        bool complete = false;
        bool prepared = false;
    };

    std::mutex mutex;
    std::map<fs::path, Directory> directories;

public:
    void reset() {
        std::lock_guard lock(mutex);
        directories.clear();
    }

    void invalidate(const fs::path &path) {
        std::lock_guard lock(mutex);
        directories.erase(path);
    }

    bool may_contain(const fs::path &path) {
        std::lock_guard lock(mutex);
        auto &directory = directories[path.parent_path()];
        if (!directory.scanned) {
            std::error_code ec;
            fs::directory_iterator entry(path.parent_path(), ec), end;
            if (ec == std::errc::no_such_file_or_directory) {
                directory.complete = true;
            } else if (!ec) {
                for (; entry != end && !ec; entry.increment(ec))
                    directory.files.insert(entry->path().filename().native());
                directory.complete = !ec;
                directory.prepared = !ec;
            }
            directory.scanned = true;
            if (!directory.complete)
                directory.files.clear();
        }
        return !directory.complete || directory.files.contains(path.filename().native());
    }

    bool prepare(const fs::path &path) {
        std::lock_guard lock(mutex);
        auto &directory = directories[path];
        if (directory.prepared)
            return true;

        std::error_code ec;
        const bool created = fs::create_directories(path, ec);
        if (ec) {
            LOG_WARN("Failed to create directory {}: {}", path, ec.message());
            return false;
        }
        directory.prepared = true;
        if (created) {
            directory.files.clear();
            directory.scanned = directory.complete = true;
        }
        return true;
    }

    void written(const fs::path &path, bool success) {
        std::lock_guard lock(mutex);
        auto &directory = directories[path.parent_path()];
        if (success) {
            if (directory.complete)
                directory.files.insert(path.filename().native());
        } else {
            directory.prepared = false;
            directory.complete = false;
        }
    }
};

static ShaderCacheIndex shader_cache_index;
#endif

static void forget_shader_packs(const fs::path &folder);
static void remove_packed_spirv(const fs::path &file);

static bool create_directories_noexcept(const fs::path &path) {
#ifdef __SWITCH__
    return shader_cache_index.prepare(path);
#else
    std::error_code ec;
    fs::create_directories(path, ec);
    if (ec) {
        LOG_WARN("Failed to create directory {}: {}", path, ec.message());
        return false;
    }
    return true;
#endif
}

static void remove_all_noexcept(const fs::path &path) {
    forget_shader_packs(path);
#ifdef __SWITCH__
    shader_cache_index.invalidate(path);
#endif
    std::error_code ec;
    fs::remove_all(path, ec);
    if (ec)
        LOG_WARN("Failed to remove stale shader path {}: {}", path, ec.message());
}

// What is left of a game's shader cache for another shader version or other GPU
// features: the programs it was made from, which preparation translates again
// (remember_programs, app/src/shader_prepare.cpp).
static void remove_translations(const fs::path &folder) {
    static constexpr std::string_view PROGRAMS[] = { "programs-seen.dat", "prepare-found.dat" };
    forget_shader_packs(folder);
#ifdef __SWITCH__
    shader_cache_index.invalidate(folder);
#endif
    std::vector<fs::path> outdated;
    std::error_code error;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        if (std::ranges::find(PROGRAMS, fs_utils::path_to_utf8(it->path().filename())) == std::end(PROGRAMS))
            outdated.push_back(it->path());
    }
    for (const fs::path &path : outdated) {
        std::error_code failure;
        fs::remove_all(path, failure);
        if (failure)
            LOG_WARN("Failed to remove stale shader path {}: {}", path, failure.message());
    }
}

// A game closed from the HOME menu ends at once. A list cut short as it was rewritten
// was thrown away at the next start, and a cut prepared-vk.dat sends the game through
// its whole shader preparation again (the likely cause of Madden NFL 13 preparing again
// every few starts, December 2026).
bool replace_file(const fs::path &path, const std::vector<std::pair<const void *, size_t>> &parts) {
    fs::path fresh = path;
    fresh += ".new";
    std::error_code error;
    if (!fs::exists(path, error) && fs::exists(fresh, error)) {
        // Finish an earlier rename before truncating ".new", or it would wipe the sole copy.
        error.clear();
        fs::rename(fresh, path, error);
        if (error)
            return false;
    }
    {
        std::ofstream file(fresh, std::ios::binary | std::ios::trunc);
        for (const auto &[data, size] : parts)
            file.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
        file.close();
        if (file.fail()) {
            std::error_code ignored;
            fs::remove(fresh, ignored);
            return false;
        }
    }
    error.clear();
    fs::remove(path, error); // Horizon does not rename over a file
    error.clear();
    fs::rename(fresh, path, error);
    return !error;
}

fs::path list_to_read(const fs::path &path) {
    std::error_code error;
    if (fs::exists(path, error))
        return path;
    fs::path fresh = path;
    fresh += ".new";
    if (!fs::exists(fresh, error))
        return path;
    error.clear();
    fs::rename(fresh, path, error);
    return error ? fresh : path;
}

// The two hashes and the flags of a ShadersHash
static constexpr size_t HASHES_ENTRY_SIZE = 2 * sizeof(Sha256Hash) + sizeof(uint32_t);

bool get_shaders_cache_hashs(State &renderer) {
#ifdef __SWITCH__
    shader_cache_index.reset();
#endif
    // its compiled shaders are read when a draw first needs them
    if (renderer.current_backend == Backend::Deko3D)
        return false;

    const std::string hash_file_name = fmt::format("hashs-{}.dat", (renderer.current_backend == Backend::OpenGL) ? "gl" : "vk");

    const auto hash_path = list_to_read(renderer.shaders_path / hash_file_name);
    std::ifstream shaders_hashs(hash_path, std::ios::in | std::ios::binary);
    if (!shaders_hashs.is_open())
        return false;

    renderer.shaders_cache_hashs.clear();
    // Read size of hashes list
    size_t size = 0;
    shaders_hashs.read((char *)&size, sizeof(size));

    // Check version of cache
    uint32_t versionInFile = 0;
    shaders_hashs.read((char *)&versionInFile, sizeof(uint32_t));
    uint32_t features_mask = 0;
    shaders_hashs.read((char *)&features_mask, sizeof(uint32_t));
    if (!shaders_hashs)
        return false;
    if (versionInFile != shader::CURRENT_VERSION || features_mask != renderer.get_features_mask()) {
        shaders_hashs.close();
        remove_translations(renderer.shaders_path);
        remove_all_noexcept(renderer.shaders_log_path);
        if (versionInFile != shader::CURRENT_VERSION)
            LOG_WARN("Current version of cache: {}, is outdated, recreate it.", versionInFile);
        else
            LOG_WARN("Incompatible GPU features enabled, recreating shader cache");
        return false;
    }
    const auto entries_begin = shaders_hashs.tellg();
    shaders_hashs.seekg(0, std::ios::end);
    const auto remaining = shaders_hashs.tellg() - entries_begin;
    if (remaining < 0 || size > static_cast<size_t>(remaining) / HASHES_ENTRY_SIZE)
        return false;
    shaders_hashs.seekg(entries_begin);

    if (renderer.current_backend == Backend::Vulkan) {
        // Read the pipeline cache
        dynamic_cast<vulkan::VKState &>(renderer).pipeline_cache.read_pipeline_cache();
    }

    // Read Hashs info value
    for (size_t a = 0; a < size; a++) {
        auto read = [&shaders_hashs]() {
            Sha256Hash hash{};

            shaders_hashs.read(reinterpret_cast<char *>(hash.data()), sizeof(Sha256Hash));

            return hash;
        };

        ShadersHash hash;
        hash.frag = read();
        hash.vert = read();
        shaders_hashs.read(reinterpret_cast<char *>(&hash.flags), sizeof(hash.flags));
        if (!shaders_hashs) {
            renderer.shaders_cache_hashs.clear();
            return false;
        }

        renderer.shaders_cache_hashs.push_back(hash);
    }

    shaders_hashs.close();

    return !renderer.shaders_cache_hashs.empty();
}

static std::vector<uint8_t> serialize_shader_hashes(State &renderer, const std::vector<ShadersHash> &hashes) {
    const size_t count = hashes.size();
    const uint32_t version = shader::CURRENT_VERSION;
    const uint32_t features = renderer.get_features_mask();
    std::vector<uint8_t> data(sizeof(count) + sizeof(version) + sizeof(features) + count * HASHES_ENTRY_SIZE);
    auto cursor = data.data();
    const auto append = [&](const void *value, size_t size) {
        std::memcpy(cursor, value, size);
        cursor += size;
    };
    append(&count, sizeof(count));
    append(&version, sizeof(version));
    append(&features, sizeof(features));
    for (const auto &hash : hashes) {
        append(hash.frag.data(), sizeof(Sha256Hash));
        append(hash.vert.data(), sizeof(Sha256Hash));
        append(&hash.flags, sizeof(hash.flags));
    }
    return data;
}

void save_shaders_cache_hashs(State &renderer, std::vector<ShadersHash> &shaders_cache_hashs) {
    if (!create_directories_noexcept(renderer.shaders_path))
        return;
    std::string hash_file_name = fmt::format("hashs-{}.dat", (renderer.current_backend == Backend::OpenGL) ? "gl" : "vk");
    const auto data = serialize_shader_hashes(renderer, shaders_cache_hashs);
    if (!replace_file(renderer.shaders_path / hash_file_name, { { data.data(), data.size() } }))
        LOG_WARN("Failed to write the shader list {}", renderer.shaders_path / hash_file_name);
}

// prepared-vk.dat: the shaders translated ahead of a game's run (State::prepare_search).
// Valid only for the shader version, GPU features and game files it was made with.
static constexpr uint32_t PREPARED_MAGIC = 0x52505856; // "VXPR"
static constexpr uint32_t PREPARED_FORMAT = 1;

// A list saved part of the way through preparation is stored under this before the
// game's signature, so it never passes for a finished one.
static constexpr std::string_view CUT_SHORT = "cut short ";

static fs::path prepared_list_path(const State &renderer) {
    return renderer.shaders_path / "prepared-vk.dat";
}

static fs::path prepared_files_path(const State &renderer) {
    return renderer.shaders_path / "prepared-files.txt";
}

// Which of the game's files differ from those the list on file was made with (the
// first few), from prepared-files.txt.
static void log_changed_files(const State &renderer) {
    std::ifstream file(prepared_files_path(renderer), std::ios::binary);
    if (!file || renderer.prepare_files.empty()) {
        LOG_INFO("Shader preparation: no record of the files the list was made with");
        return;
    }
    const std::string before((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto parse = [](const std::string &text) {
        std::map<std::string, std::string> files;
        size_t at = 0;
        while (at < text.size()) {
            const size_t end = std::min(text.find('\n', at), text.size());
            const std::string line = text.substr(at, end - at);
            if (const size_t tab = line.rfind('\t'); tab != std::string::npos)
                files[line.substr(0, tab)] = line.substr(tab + 1);
            at = end + 1;
        }
        return files;
    };
    const auto old_files = parse(before), new_files = parse(renderer.prepare_files);
    int changed = 0;
    for (const auto &[name, size] : new_files) {
        const auto it = old_files.find(name);
        if (it != old_files.end() && it->second == size)
            continue;
        if (++changed <= 5)
            LOG_INFO("Shader preparation: {} {}", name,
                it == old_files.end() ? fmt::format("is new ({} bytes)", size) : fmt::format("was {} bytes, now {}", it->second, size));
    }
    for (const auto &[name, size] : old_files) {
        if (new_files.contains(name))
            continue;
        if (++changed <= 5)
            LOG_INFO("Shader preparation: {} ({} bytes) is gone", name, size);
    }
    LOG_INFO("Shader preparation: {} of the game's files differ ({} now, {} then)", changed, new_files.size(), old_files.size());
}

bool load_prepared_shaders(State &renderer, const std::string &signature) {
    renderer.prepared_shaders.clear();
    // its pack of compiled shaders holds them
    if (renderer.current_backend == Backend::Deko3D)
        return renderer.is_prepared(signature);
    std::ifstream file(list_to_read(prepared_list_path(renderer)), std::ios::binary);
    if (!file) {
        LOG_INFO("Shader preparation: no list of prepared shaders on file; preparing");
        return false;
    }
    uint32_t header[5]{};
    file.read(reinterpret_cast<char *>(header), sizeof(header));
    // Why a list on file is not used (so the game prepares again) is logged.
    if (!file || header[0] != PREPARED_MAGIC || header[1] != PREPARED_FORMAT || header[4] > 4096) {
        LOG_INFO("Shader preparation: the list on file is unreadable or of another format; preparing again");
        return false;
    }
    if (header[2] != shader::CURRENT_VERSION || header[3] != renderer.get_features_mask()) {
        LOG_INFO("Shader preparation: the list on file was made for shader version {} and GPU features 0x{:X}, now {} and 0x{:X}; preparing again",
            header[2], header[3], shader::CURRENT_VERSION, renderer.get_features_mask());
        return false;
    }
    std::string stored(header[4], '\0');
    file.read(stored.data(), stored.size());
    uint32_t count = 0;
    file.read(reinterpret_cast<char *>(&count), sizeof(count));
    if (!file) {
        LOG_INFO("Shader preparation: the list on file is cut short; preparing again");
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        Sha256Hash hash{};
        if (!file.read(reinterpret_cast<char *>(hash.data()), hash.size())) {
            renderer.prepared_shaders.clear();
            LOG_INFO("Shader preparation: the list on file is cut short; preparing again");
            return false;
        }
        renderer.prepared_shaders.insert(hash);
    }
    if (stored == std::string(CUT_SHORT) + signature) {
        LOG_INFO("Shader preparation: the last one was cut short; keeping its {} prepared shaders and going on",
            renderer.prepared_shaders.size());
        return false;
    }
    if (stored != signature) {
        // The shaders already prepared stay prepared: they are known by their own
        // contents, and the shader version and GPU features still match. Only the
        // search runs again, for programs the changed files may add.
        LOG_INFO("Shader preparation: the game's files changed since the list on file was made; keeping its {} prepared shaders and "
                 "looking for new ones",
            renderer.prepared_shaders.size());
        log_changed_files(renderer);
        return false;
    }
    renderer.prepare_signature = signature;
    return true;
}

std::set<Sha256Hash> drop_prepared_shaders(State &renderer) {
    std::set<Sha256Hash> dropped;
    const fs::path list = prepared_list_path(renderer);
    std::ifstream file(list_to_read(list), std::ios::binary);
    if (!file)
        return dropped;
    uint32_t header[5]{};
    file.read(reinterpret_cast<char *>(header), sizeof(header));
    if (file && header[0] == PREPARED_MAGIC && header[1] == PREPARED_FORMAT && header[4] <= 4096) {
        file.seekg(header[4], std::ios::cur);
        uint32_t count = 0;
        file.read(reinterpret_cast<char *>(&count), sizeof(count));
        for (uint32_t i = 0; file && i < count && i < 65536; ++i) {
            Sha256Hash hash{};
            if (file.read(reinterpret_cast<char *>(hash.data()), hash.size()))
                dropped.insert(hash);
        }
    }
    file.close();
    // Their translations were made before any draw: the game makes its own again.
    std::error_code error;
    for (const Sha256Hash &hash : dropped)
        for (const char *const precision : { "unrounded", "fp0", "fp1" })
            remove_packed_spirv(renderer.shaders_path / fmt::format("vk{}-{}-{}.spv", header[2], precision, hex_string(hash)));
    fs::remove(list, error);
    fs::path fresh = list;
    fresh += ".new";
    fs::remove(fresh, error);
    switch_commit_storage();
    return dropped;
}

static void write_prepared_list(State &renderer, const std::string &stored, const std::vector<Sha256Hash> &hashes) {
    if (!create_directories_noexcept(renderer.shaders_path))
        return;
    const uint32_t header[5] = { PREPARED_MAGIC, PREPARED_FORMAT, shader::CURRENT_VERSION,
        renderer.get_features_mask(), static_cast<uint32_t>(stored.size()) };
    const uint32_t count = static_cast<uint32_t>(hashes.size());
    if (!replace_file(prepared_list_path(renderer), { { header, sizeof(header) }, { stored.data(), stored.size() },
            { &count, sizeof(count) }, { hashes.data(), hashes.size() * sizeof(Sha256Hash) } }))
        LOG_WARN("Failed to write the prepared shader list in {}", renderer.shaders_path);
    if (!renderer.prepare_files.empty())
        replace_file(prepared_files_path(renderer), { { renderer.prepare_files.data(), renderer.prepare_files.size() } });
    switch_commit_storage();
}

void save_prepared_shaders(State &renderer, const std::string &signature) {
    if (renderer.current_backend == Backend::Deko3D) {
        renderer.set_prepared(signature);
        return;
    }
    write_prepared_list(renderer, signature, { renderer.prepared_shaders.begin(), renderer.prepared_shaders.end() });
}

void save_prepared_checkpoint(State &renderer, const std::string &signature, const std::vector<Sha256Hash> &hashes) {
    if (renderer.current_backend == Backend::Deko3D)
        return;
    write_prepared_list(renderer, std::string(CUT_SHORT) + signature, hashes);
}

template <typename R>
static R load_shader_generic(const fs::path &shader_path) {
#ifdef __SWITCH__
    if (!shader_cache_index.may_contain(shader_path)) {
        return {};
    }
#endif
    std::ifstream file(shader_path, std::ios::binary | std::ios::ate);
    if (!file)
        return {};

    const auto size = static_cast<std::streamoff>(file.tellg());
    if (size <= 0 || size % sizeof(typename R::value_type) != 0)
        return {};

    R source;
    source.resize(static_cast<size_t>(size) / sizeof(typename R::value_type));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(source.data()), size))
        return {};

    return source;
}

static void save_shader_data(const fs::path &path, const void *data, size_t size) {
#ifdef __SWITCH__
    std::ofstream file(path, std::ios::binary);
    file.write(static_cast<const char *>(data), size);
    file.close();
    const bool success = !file.fail();
    shader_cache_index.written(path, success);
    if (!success)
        LOG_WARN("Failed to write shader cache {}", path);
#else
    fs_utils::dump_data(path, data, size);
#endif
}

// Shader packs. Each cache folder (State::shaders_path) keeps its translated SPIR-V
// shaders in two files, shaders.pack (the shaders, one after another) and shaders.idx
// (each one's name, place and checksum), instead of a file per shader. A FAT32 folder
// holds 65,534 entries, seven for each of the long shader names: past 9,362 shaders
// every new one failed to save, so a game with tens of thousands of programs (The
// Amazing Spider-Man, Secret of Mana) translated them again at every start, and each
// file made in a folder that full read all of it (0.6 s a shader near the limit,
// 2026-12). The names stay the old file names ("vk<version>-fp<n>-<hash>.spv"); a
// shader the pack lacks is read from its old file, when there is one, and copied in.
namespace {
constexpr uint32_t PACK_MAGIC = 0x4B505356; // "VSPK"
constexpr uint32_t PACK_FORMAT = 1;
constexpr uint32_t INDEX_MAGIC = 0x52495356; // "VSIR"
constexpr uint32_t REMOVED = 0xFFFFFFFFu;
constexpr uint32_t MAX_PACKED_SHADER = 16u << 20;
// Kept under 2 GiB (32-bit file offsets).
constexpr int64_t MAX_PACK_BYTES = 0x7F000000;

uint32_t pack_checksum(const void *data, size_t size) {
    uint32_t value = 2166136261u; // FNV-1a
    const auto *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i)
        value = (value ^ bytes[i]) * 16777619u;
    return value;
}

struct PackIndexRecord {
    uint32_t magic;
    uint32_t size; // REMOVED for a shader taken out
    uint64_t offset; // in shaders.pack
    uint32_t checksum;
    uint16_t name_size;
    uint16_t reserved;
};
static_assert(sizeof(PackIndexRecord) == 24);

class ShaderPack {
public:
    explicit ShaderPack(fs::path folder)
        : folder(std::move(folder)) {}
    ~ShaderPack() {
        if (data)
            std::fclose(data);
        if (index)
            std::fclose(index);
    }

    std::vector<uint32_t> read(const std::string &name) {
        std::lock_guard lock(mutex);
        if (!open())
            return {};
        const auto found = entries.find(name);
        if (found == entries.end())
            return {};
        const Entry entry = found->second;
        std::vector<uint32_t> words(entry.size / sizeof(uint32_t));
        if (entry.size % sizeof(uint32_t) != 0 || fseeko(data, static_cast<off_t>(entry.offset), SEEK_SET) != 0
            || std::fread(words.data(), 1, entry.size, data) != entry.size || pack_checksum(words.data(), entry.size) != entry.checksum) {
            LOG_WARN("Shader cache: {} did not read back whole from the pack; it is translated again", name);
            entries.erase(found);
            return {};
        }
        return words;
    }

    bool write(const std::string &name, const void *bytes, size_t size) {
        if (size == 0 || size > MAX_PACKED_SHADER || name.empty() || name.size() > 255)
            return false;
        std::lock_guard lock(mutex);
        if (!open() || fseeko(data, 0, SEEK_END) != 0)
            return false;
        const int64_t offset = ftello(data);
        if (offset < 8 || offset + static_cast<int64_t>(size) > MAX_PACK_BYTES) {
            if (!full_logged) {
                full_logged = true;
                LOG_WARN("Shader cache: the pack in {} is full; new shaders are not kept", folder);
            }
            return false;
        }
        if (std::fwrite(bytes, 1, size, data) != size || std::fflush(data) != 0) {
            LOG_WARN("Shader cache: failed to write {} to the pack in {}", name, folder);
            return false;
        }
        const uint32_t checksum = pack_checksum(bytes, size);
        // The index record goes after the shader is on the card: one for a shader that
        // did not make it is dropped when the pack is opened (past the pack's end).
        if (!append_index(name, static_cast<uint32_t>(size), static_cast<uint64_t>(offset), checksum))
            return false;
        entries[name] = { static_cast<uint64_t>(offset), static_cast<uint32_t>(size), checksum };
        return true;
    }

    bool contains(const std::string &name) {
        std::lock_guard lock(mutex);
        return open() && entries.contains(name);
    }

    void visit(const std::function<void(std::string_view)> &visitor) {
        std::lock_guard lock(mutex);
        if (!open())
            return;
        for (const auto &[name, entry] : entries)
            visitor(name);
    }

    void remove(const std::string &name) {
        std::lock_guard lock(mutex);
        if (open() && entries.erase(name))
            append_index(name, REMOVED, 0, 0);
    }

private:
    struct Entry {
        uint64_t offset;
        uint32_t size;
        uint32_t checksum;
    };

    fs::path folder;
    std::mutex mutex;
    FILE *data = nullptr;
    FILE *index = nullptr;
    bool opened = false;
    bool usable = false;
    bool full_logged = false;
    std::unordered_map<std::string, Entry> entries;

    static FILE *open_file(const fs::path &path) {
        const std::string text = fs_utils::path_to_utf8(path);
        FILE *file = std::fopen(text.c_str(), "r+b");
        return file ? file : std::fopen(text.c_str(), "w+b");
    }

    // With the mutex held: opens the two files once and reads the index.
    bool open() {
        if (opened)
            return usable;
        opened = true;
        if (!create_directories_noexcept(folder))
            return false;
        data = open_file(folder / "shaders.pack");
        index = open_file(folder / "shaders.idx");
        if (!data || !index) {
            LOG_WARN("Shader cache: cannot open the shader pack in {}", folder);
            return false;
        }

        fseeko(data, 0, SEEK_END);
        int64_t data_size = ftello(data);
        uint32_t header[2]{};
        fseeko(data, 0, SEEK_SET);
        if (data_size < static_cast<int64_t>(sizeof(header)) || std::fread(header, 1, sizeof(header), data) != sizeof(header)
            || header[0] != PACK_MAGIC || header[1] != PACK_FORMAT) {
            // New, or not a pack of this format: started over, with an empty index.
            const uint32_t fresh[2] = { PACK_MAGIC, PACK_FORMAT };
            if (ftruncate(fileno(data), 0) != 0 || ftruncate(fileno(index), 0) != 0 || fseeko(data, 0, SEEK_SET) != 0
                || std::fwrite(fresh, 1, sizeof(fresh), data) != sizeof(fresh) || std::fflush(data) != 0) {
                LOG_WARN("Shader cache: cannot start a shader pack in {}", folder);
                return false;
            }
            data_size = sizeof(fresh);
        }

        fseeko(index, 0, SEEK_END);
        const int64_t index_size = ftello(index);
        if (index_size < 0) {
            LOG_WARN("Shader cache: cannot read the shader index in {}", folder);
            return false;
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(index_size));
        if (!bytes.empty() && (fseeko(index, 0, SEEK_SET) != 0 || std::fread(bytes.data(), 1, bytes.size(), index) != bytes.size())) {
            LOG_WARN("Shader cache: cannot read the shader index in {}", folder);
            return false;
        }
        size_t at = 0;
        int dropped = 0;
        while (at + sizeof(PackIndexRecord) <= bytes.size()) {
            PackIndexRecord record;
            std::memcpy(&record, bytes.data() + at, sizeof(record));
            if (record.magic != INDEX_MAGIC || record.name_size == 0 || at + sizeof(record) + record.name_size > bytes.size())
                break;
            std::string name(reinterpret_cast<const char *>(bytes.data() + at + sizeof(record)), record.name_size);
            if (record.size == REMOVED) {
                entries.erase(name);
            } else if (record.size > 0 && record.size % sizeof(uint32_t) == 0 && record.size <= MAX_PACKED_SHADER
                && record.offset >= sizeof(header) && record.offset <= static_cast<uint64_t>(data_size)
                && record.size <= static_cast<uint64_t>(data_size) - record.offset) {
                entries[std::move(name)] = { record.offset, record.size, record.checksum };
            } else {
                entries.erase(name);
                dropped++;
            }
            at += sizeof(record) + record.name_size;
        }
        // A record cut short (the console turned off as it was written) is cut off, so
        // the next ones follow whole records.
        if (at != bytes.size() && ftruncate(fileno(index), static_cast<off_t>(at)) != 0) {
            LOG_WARN("Shader cache: cannot cut a broken record off the shader index in {}", folder);
            return false;
        }
        usable = true;
        LOG_INFO("Shader cache: {} shaders in the pack ({} MiB){}", entries.size(), data_size >> 20,
            dropped || at != bytes.size() ? fmt::format("; {} records dropped as incomplete", dropped + (at != bytes.size())) : std::string());
        return true;
    }

    bool append_index(const std::string &name, uint32_t size, uint64_t offset, uint32_t checksum) {
        PackIndexRecord record{ INDEX_MAGIC, size, offset, checksum, static_cast<uint16_t>(name.size()), 0 };
        if (fseeko(index, 0, SEEK_END) != 0) {
            LOG_WARN("Shader cache: failed to seek the shader index in {}", folder);
            return false;
        }
        const int64_t end = ftello(index);
        if (end < 0 || std::fwrite(&record, 1, sizeof(record), index) != sizeof(record)
            || std::fwrite(name.data(), 1, name.size(), index) != name.size() || std::fflush(index) != 0) {
            LOG_WARN("Shader cache: failed to write the shader index in {}", folder);
            if (end >= 0) {
                std::clearerr(index);
                if (ftruncate(fileno(index), static_cast<off_t>(end)) != 0 || fseeko(index, static_cast<off_t>(end), SEEK_SET) != 0)
                    usable = false;
            }
            return false;
        }
        return true;
    }
};

std::mutex packs_mutex;
std::map<fs::path, std::shared_ptr<ShaderPack>> packs;

std::shared_ptr<ShaderPack> pack_for(const fs::path &folder) {
    std::lock_guard lock(packs_mutex);
    auto &pack = packs[folder];
    if (!pack)
        pack = std::make_shared<ShaderPack>(folder);
    return pack;
}

// The packs in this folder or under it are closed (before it is removed).
void forget_packs(const fs::path &folder) {
    std::lock_guard lock(packs_mutex);
    const std::string prefix = fs_utils::path_to_utf8(folder);
    std::erase_if(packs, [&](const auto &pack) { return fs_utils::path_to_utf8(pack.first).starts_with(prefix); });
}

std::string pack_name(const fs::path &file) {
    return fs_utils::path_to_utf8(file.filename());
}

// An old file of the per-shader layout, if this shader has one.
bool old_shader_file_exists(const fs::path &file) {
#ifdef __SWITCH__
    if (!shader_cache_index.may_contain(file))
        return false;
#endif
    std::error_code error;
    return fs::exists(file, error);
}
} // namespace

static std::vector<uint32_t> read_packed_spirv(const fs::path &file) {
    const auto pack = pack_for(file.parent_path());
    const std::string name = pack_name(file);
    std::vector<uint32_t> words = pack->read(name);
    if (!words.empty())
        return words;
    // From before the pack: copied into it, so the next start reads it there.
    words = load_shader_generic<std::vector<uint32_t>>(file);
    if (!words.empty())
        pack->write(name, words.data(), words.size() * sizeof(uint32_t));
    return words;
}

static void write_packed_spirv(const fs::path &file, const void *data, size_t size) {
    // A pack that cannot be opened, or is full, leaves the shader to its own file.
    const auto pack = pack_for(file.parent_path());
    const std::string name = pack_name(file);
    if (!pack->write(name, data, size)) {
        pack->remove(name);
        save_shader_data(file, data, size);
    }
}

static void remove_packed_spirv(const fs::path &file) {
    pack_for(file.parent_path())->remove(pack_name(file));
    std::error_code error;
    fs::remove(file, error);
}

static void forget_shader_packs(const fs::path &folder) {
    forget_packs(folder);
}

// The old per-shader layout keeps working in a folder this small (its files are
// copied into the pack as they are read); a bigger one is set aside and removed, and
// the game prepares its shaders again into the pack (cheaper than opening each file
// in a folder that size).
static constexpr size_t OLD_LAYOUT_KEPT = 1024;

// Removing such a folder is slow (FAT32 looks through every entry of a folder that size
// for each file it deletes) and the SD card answers nothing else meanwhile: one call
// for the whole folder held a game's start behind it for minutes (a black screen, and
// no log, as vista.log is on the card too). So a game's start only sets the folder
// aside, and the home screen removes it a file at a time, letting other reads in
// between; whatever is left goes on at the next home screen.
void remove_old_shader_folders(const fs::path &shaders_root) {
    static std::atomic<bool> started{ false };
    if (started.exchange(true))
        return;
    std::error_code error;
    std::vector<fs::path> folders;
    for (fs::directory_iterator game(shaders_root, error), end; !error && game != end; game.increment(error)) {
        std::error_code inner;
        if (!game->is_directory(inner))
            continue;
        for (fs::directory_iterator it(game->path(), inner), end2; !inner && it != end2; it.increment(inner)) {
            std::error_code type;
            if (it->path().extension() == ".old" && it->is_directory(type))
                folders.push_back(it->path());
        }
    }
    if (folders.empty())
        return;
    // Never joined: the home screen's end (a game starting) ends it, and the next home
    // screen takes up what is left.
    new std::thread([folders] {
        switch_allow_helper_core("old shader cleaner");
        switch_use_background_storage();
        for (const fs::path &folder : folders) {
            const auto start = std::chrono::steady_clock::now();
            std::vector<fs::path> files;
            std::error_code error;
            for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
                files.push_back(it->path());
            LOG_INFO("Shader cache: removing the old folder {} ({} files), a file at a time", folder, files.size());
            size_t removed = 0;
            for (const fs::path &file : files) {
                std::error_code ignored;
                if (fs::is_directory(file, ignored))
                    fs_utils::remove_path(file, ignored);
                else
                    fs::remove(file, ignored);
                removed++;
                // Room for the home screen's own reads between two deletions.
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::error_code last;
            fs::remove(folder, last);
            LOG_INFO("Shader cache: {} files of the old folder {} removed in {:.1f} s{}", removed, folder,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                last ? fmt::format(" (the folder itself stays: {})", last.message()) : std::string());
        }
    });
}

void tidy_shader_cache(State &renderer) {
    const fs::path folder = renderer.shaders_path;
    const fs::path aside = folder.parent_path() / (fs_utils::path_to_utf8(folder.filename()) + ".old");
    std::error_code error;
    if (fs::exists(aside, error))
        LOG_INFO("Shader cache: the old folder {} is still being removed, from the home screen", aside);
    if (fs::exists(folder / "shaders.pack", error) || !fs::is_directory(folder, error))
        return;

    size_t files = 0;
    for (fs::directory_iterator it(folder, error), end; !error && it != end && files <= OLD_LAYOUT_KEPT; it.increment(error)) {
        if (it->path().extension() == ".spv")
            files++;
    }
    if (files <= OLD_LAYOUT_KEPT)
        return;

    forget_packs(folder);
#ifdef __SWITCH__
    shader_cache_index.invalidate(folder);
#endif
    fs::rename(folder, aside, error);
    if (error) {
        LOG_WARN("Shader cache: {} holds over {} shader files but could not be set aside: {}", folder, OLD_LAYOUT_KEPT, error.message());
        return;
    }
    fs::create_directories(folder, error);
    // The lists stay: the shaders this game used and the programs it found and made.
    // prepared-vk.dat does not, so preparation runs again, into the pack.
    const std::string kept[] = { "hashs-vk.dat", "hashs-gl.dat", "programs-seen.dat", "prepare-found.dat",
        fmt::format("pipeline-cache-vk{}.dat", shader::CURRENT_VERSION) };
    for (const std::string &name : kept) {
        std::error_code ignored;
        if (fs::exists(aside / name, ignored))
            fs::rename(aside / name, folder / name, ignored);
    }
    LOG_INFO("Shader cache: {} held over {} shader files, one each (too many for a FAT32 folder to handle quickly); "
             "set aside for the home screen to remove, and this game's shaders go into one pack from now on",
        folder, OLD_LAYOUT_KEPT);
    switch_commit_storage();
}

bool shader_cache_has(const fs::path &shader_path) {
    return pack_for(shader_path.parent_path())->contains(pack_name(shader_path)) || old_shader_file_exists(shader_path);
}

void visit_cached_shaders(const fs::path &folder, const std::function<void(std::string_view name)> &visit) {
    pack_for(folder)->visit(visit);
    std::error_code error;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
        visit(pack_name(it->path()));
}

// programs-seen.dat, beside the shader cache: every GXP program translated for this
// game as it was (its hash, size and bytes). The cache keeps only what they became,
// which a new shader version cannot use; shader preparation translates these again
// at the next start after one (app/src/shader_prepare.cpp), so a game that makes its
// programs as it runs (vitaGL ports through Sony's shader compiler, generated
// shaders) does not stutter through them again after an update.
void remember_programs(const fs::path &dir, const std::vector<const SceGxmProgram *> &programs) {
    static constexpr uintmax_t MAX_SEEN_BYTES = 32u << 20;
    static std::mutex mutex;
    static fs::path known_dir;
    static std::set<Sha256Hash> known;
    static bool full = false;
    const fs::path path = dir / "programs-seen.dat";
    std::lock_guard lock(mutex);
    if (known_dir != dir) {
        known_dir = dir;
        known.clear();
        // Read in one go (small: a program is a few KiB) for the hashes it holds.
        std::error_code ec;
        const uintmax_t bytes = fs::file_size(path, ec);
        full = !ec && bytes > MAX_SEEN_BYTES;
        if (!ec && !full) {
            std::vector<uint8_t> data(static_cast<size_t>(bytes));
            std::ifstream in(path, std::ios::binary);
            if (in.read(reinterpret_cast<char *>(data.data()), data.size())) {
                size_t at = 0;
                while (at + 36 <= data.size()) {
                    Sha256Hash seen{};
                    uint32_t size = 0;
                    std::memcpy(seen.data(), data.data() + at, seen.size());
                    std::memcpy(&size, data.data() + at + 32, sizeof(size));
                    if (size == 0 || size > data.size() - at - 36)
                        break;
                    known.insert(seen);
                    at += 36 + static_cast<size_t>(size);
                }
                if (at != data.size()) {
                    in.close();
                    fs::resize_file(path, at, ec);
                }
            }
        }
    }
    if (full)
        return;
    std::vector<std::pair<Sha256Hash, const SceGxmProgram *>> pending;
    std::set<Sha256Hash> pending_hashes;
    uintmax_t pending_bytes = 0;
    for (const SceGxmProgram *const program : programs) {
        if (!program || program->size == 0)
            continue;
        const Sha256Hash hash = sha256(program, program->size);
        if (known.contains(hash) || !pending_hashes.insert(hash).second)
            continue;
        pending.emplace_back(hash, program);
        pending_bytes += hash.size() + sizeof(uint32_t) + static_cast<uintmax_t>(program->size);
    }
    if (pending.empty() || !create_directories_noexcept(dir))
        return;

    std::error_code ec;
    uintmax_t before = 0;
    bool existed = false;
    if (fs::exists(path, ec)) {
        before = fs::file_size(path, ec);
        if (ec) {
            LOG_WARN("Shader cache: failed to inspect {}: {}", path, ec.message());
            return;
        }
        existed = true;
    } else if (ec) {
        LOG_WARN("Shader cache: failed to inspect {}: {}", path, ec.message());
        return;
    }
    if (before > MAX_SEEN_BYTES) {
        full = true;
        return;
    }

    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out.is_open()) {
        LOG_WARN("Shader cache: failed to open {} for writing", path);
        return;
    }
    for (const auto &[hash, program] : pending) {
        const uint32_t size = program->size;
        out.write(reinterpret_cast<const char *>(hash.data()), hash.size());
        out.write(reinterpret_cast<const char *>(&size), sizeof(size));
        out.write(reinterpret_cast<const char *>(program), size);
    }
    out.flush();
    const bool ok = static_cast<bool>(out);
    out.close();
    if (!ok || out.fail()) {
        LOG_WARN("Shader cache: failed to write to {}", path);
        std::error_code trim_ec;
        if (existed)
            fs::resize_file(path, before, trim_ec);
        else
            fs::remove(path, trim_ec);
        return;
    }
    known.insert(pending_hashes.begin(), pending_hashes.end());
    if (before + pending_bytes > MAX_SEEN_BYTES)
        full = true;
}

static shader::GeneratedShader load_shader_generic(shader::Target target, const SceGxmProgram &program, const Sha256Hash &hash, const FeatureState &features, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shaderlog_path, const char *shader_type_str, const std::string &shader_version, bool shader_cache, bool shader_debug_dump, bool lookup_cache = true) {
    const std::string hash_text = hex_string(hash);
    // Set Shader Hash with Version
    const std::string hash_hex_ver = fmt::format("{}-{}", shader_version, hash_text);
    const auto get_shader_path = [&](const char *ext) {
        return shader_cache_path / fmt::format("{}.{}", hash_hex_ver, ext);
    };
    const auto get_shaderlog_path = [&](const char *ext) {
        return shaderlog_path / fmt::format("{}.{}", hash_hex_ver, ext);
    };

    const auto shader_path = get_shader_path(shader_type_str);
    if (shader_cache && lookup_cache) {
        if (target == shader::Target::GLSLOpenGL) {
            std::string source = load_shader_generic<std::string>(shader_path);
            if (!source.empty()) {
                return { source, std::vector<uint32_t>() };
            }
        } else {
            std::vector<uint32_t> source = read_packed_spirv(get_shader_path("spv"));
            if (!source.empty())
                return { "", source };
        }
    }

    LOG_INFO("Generating {} shader {}", shader_type_str, hash_text);
    const auto generate_start = std::chrono::steady_clock::now();

    const bool cache_directory_ready = !shader_cache || create_directories_noexcept(shader_cache_path);
    bool write_shader_debug_files = shader_debug_dump;
    fs::path shader_log_path;
    if (write_shader_debug_files) {
        write_shader_debug_files = create_directories_noexcept(shaderlog_path);
        if (write_shader_debug_files) {
            shader_log_path = get_shaderlog_path("gxp");
            fs_utils::dump_data(shader_log_path, &program, program.size);
        }
    }

    const auto write_data_with_ext = [&](const std::string &ext, const std::string &data) {
        fs::path out_path;
        if (ext == shader_type_str && target == shader::Target::GLSLOpenGL) {
            if (!shader_cache || !cache_directory_ready)
                return true;
            out_path = shader_path;
        } else {
            if (!write_shader_debug_files)
                return true;
            out_path = shader_log_path;
            out_path.replace_extension(ext);
        }
        save_shader_data(out_path, data.c_str(), data.size());
        return true;
    };

    std::function<bool(const std::string &, const std::string &)> dumper;
    if (write_shader_debug_files || target == shader::Target::GLSLOpenGL)
        dumper = write_data_with_ext;

    // Keep the embedded source name independent of cache variants.
    const auto source_hash = hex_string(sha256(&program, program.size));
    auto source = shader::convert_gxp(program, source_hash, features, target, hints, maskupdate, false, dumper);
    LOG_INFO("Generated {} shader {} in {} ms", shader_type_str, hash_text.substr(0, 16),
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - generate_start).count());

    // The binary SPIR-V cache is required for performance; textual disassembly
    // and GXP dumps above are optional diagnostics.
    if (shader_cache && cache_directory_ready && target != shader::Target::GLSLOpenGL) {
        if (!source.spirv.empty()) {
            write_packed_spirv(get_shader_path("spv"), source.spirv.data(), sizeof(uint32_t) * source.spirv.size());
            remember_programs(shader_cache_path, { &program });
        }
    }

    // Commit storage periodically instead of after every shader.
    if (shader_cache && cache_directory_ready) {
        static std::mutex commit_mutex;
        static std::chrono::steady_clock::time_point next_commit{};
        const auto now = std::chrono::steady_clock::now();
        const std::lock_guard<std::mutex> lock(commit_mutex);
        if (now >= next_commit) {
            next_commit = now + std::chrono::seconds(5);
            switch_commit_storage();
        }
    }

    return source;
}

std::string load_glsl_shader(const SceGxmProgram &program, const Sha256Hash &hash, const FeatureState &features, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache, bool shader_debug_dump) {
    SceGxmProgramType program_type = program.get_type();

    auto shader_type_to_str = [](SceGxmProgramType type) {
        return (type == SceGxmProgramType::Vertex) ? "vert" : ((type == SceGxmProgramType::Fragment) ? "frag" : "unknown");
    };

    const char *shader_type_str = shader_type_to_str(program_type);

    return load_shader_generic(shader::Target::GLSLOpenGL, program, hash, features, hints, maskupdate, shader_cache_path, shader_log_path, shader_type_str, shader_version, shader_cache, shader_debug_dump).glsl;
}

std::vector<uint32_t> load_spirv_shader(const SceGxmProgram &program, const Sha256Hash &hash, const FeatureState &features, bool is_vulkan, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache, bool shader_debug_dump, bool lookup_cache) {
    const shader::Target target = is_vulkan ? shader::Target::SpirVVulkan : shader::Target::SpirVOpenGL;
    auto shader_type_to_str = [](SceGxmProgramType type) {
        return (type == SceGxmProgramType::Vertex) ? "vert.spv.txt" : ((type == SceGxmProgramType::Fragment) ? "frag.spv.txt" : "unknown.spv.txt");
    };
    const char *shader_type_str = shader_type_to_str(program.get_type());

    return load_shader_generic(target, program, hash, features, hints, maskupdate, shader_cache_path, shader_log_path, shader_type_str, shader_version, shader_cache, shader_debug_dump, lookup_cache).spirv;
}

void save_shader_spirv(const fs::path &shader_path, const std::vector<uint32_t> &spirv, const SceGxmProgram &program) {
    if (!create_directories_noexcept(shader_path.parent_path()))
        return;
    write_packed_spirv(shader_path, spirv.data(), sizeof(uint32_t) * spirv.size());
    remember_programs(shader_path.parent_path(), { &program });
}

std::string pre_load_shader_glsl(const fs::path &shader_path) {
    return load_shader_generic<std::string>(shader_path);
}

std::vector<uint32_t> pre_load_shader_spirv(const fs::path &shader_path) {
    return read_packed_spirv(shader_path);
}

} // namespace renderer
