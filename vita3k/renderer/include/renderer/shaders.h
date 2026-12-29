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

#include <set>

#include <shader/spirv_recompiler.h>
#include <util/fs.h>
#include <util/hash.h>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct SceGxmProgram;
struct FeatureState;
struct MemState;

namespace renderer {

struct Context;
struct ShadersHash;
struct State;

// The lists beside a game's shaders (hashs-vk.dat, prepared-vk.dat, the pipeline cache)
// are rewritten while it runs. replace_file writes one whole under "<name>.new", then
// puts it in the old one's place; list_to_read is the file to read (the ".new" one when
// the console stopped between the two).
bool replace_file(const fs::path &path, const std::vector<std::pair<const void *, size_t>> &parts);
fs::path list_to_read(const fs::path &path);

// A program is translated again for textures with another type or number of components, see shader::Hints.
// Sets the hashes of the record to those of the shaders for the programs and textures of the next draw.
void update_shader_hashes(Context &context, const MemState &mem, const FeatureState &features);

// Whether programs are translated differently for textures of these formats
bool needs_other_shaders(SceGxmTextureFormat format, SceGxmTextureFormat other);

// Keep generated depth-replacement variants distinct in memory and on disk.
Sha256Hash get_depth_variant_hash(const Sha256Hash &hash, bool replacement);

// Shaders.
bool get_shaders_cache_hashs(State &renderer);
bool load_prepared_shaders(State &renderer, const std::string &signature);
void save_prepared_shaders(State &renderer, const std::string &signature);
// What preparation has made so far, on file as cut short: a start closed during the
// step goes on from there next time.
void save_prepared_checkpoint(State &renderer, const std::string &signature, const std::vector<Sha256Hash> &hashes);
// Removes what preparation made for this game (prepared-vk.dat and the translations it
// lists), for a game whose preparation is turned off; returns the removed shaders.
std::set<Sha256Hash> drop_prepared_shaders(State &renderer);
// Keeps programs the game translated as it ran for later preparations (programs-seen.dat).
void remember_programs(const fs::path &dir, const std::vector<const SceGxmProgram *> &programs);
void save_shaders_cache_hashs(State &renderer, std::vector<ShadersHash> &shaders_cache_hashs);
std::string load_glsl_shader(const SceGxmProgram &program, const Sha256Hash &hash, const FeatureState &features, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache, bool shader_debug_dump);
// Writes a translation that load_spirv_shader was told not to write itself
void save_shader_spirv(const fs::path &shader_path, const std::vector<uint32_t> &spirv, const SceGxmProgram &program);
std::vector<uint32_t> load_spirv_shader(const SceGxmProgram &program, const Sha256Hash &hash, const FeatureState &features, bool is_vulkan, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache, bool shader_debug_dump, bool lookup_cache = true);
std::string pre_load_shader_glsl(const fs::path &shader_path);
std::vector<uint32_t> pre_load_shader_spirv(const fs::path &shader_path);
// Whether the shader cache holds this shader (in the folder's pack, or as an old file).
bool shader_cache_has(const fs::path &shader_path);
// The file names of all the shaders in a cache folder, the ones in its pack included
void visit_cached_shaders(const fs::path &folder, const std::function<void(std::string_view name)> &visit);
// At a game's start, before its shader cache is read: a folder of the old one-file-per-
// shader layout that grew past what FAT32 handles is set aside (<folder>.old).
void tidy_shader_cache(State &renderer);
// On the home screen: removes the folders tidy_shader_cache set aside under
// shaders_root (<game>/<module>.old), a file at a time on a background thread.
void remove_old_shader_folders(const fs::path &shaders_root);

} // namespace renderer
