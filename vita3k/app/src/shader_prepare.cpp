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

// Shader preparation, the part that reads the game: the GXP programs a game ships,
// found without running it, so the boot step can translate them before its first frame
// (renderer::State::prepare_search). Programs sit in the executables' segments
// (eboot.bin and the .suprx modules, which may be zlib-compressed), in loose files and
// in the game's archives, stored as they are or inside zlib or gzip streams (Sonic &
// All-Stars Racing Transformed keeps its 112 in compressed blocks of two archives).
// What a search found is kept beside the shader cache, so a new shader version
// translates them again without reading the game's files.

#include <app/functions.h>

#include <gxm/types.h>
#include <renderer/state.h>
#include <util/elf.h>
#include <util/hash.h>
#include <util/log.h>
#include <util/switch_thread.h>

#include <fmt/format.h>

#include <miniz.h>
#include <self.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <set>
#include <thread>

namespace app {

namespace {

constexpr uint64_t MAX_EXECUTABLE_BYTES = 96ull << 20;
constexpr uint32_t GXP_MAGIC = 0x00505847; // "GXP\0"
constexpr uint32_t SCE_MAGIC = 0x00454353; // "SCE\0"
constexpr uint32_t ELF_MAGIC = 0x464C457F; // "\x7F" "ELF"
constexpr uint32_t MAX_PROGRAM_BYTES = 4u << 20;
constexpr size_t HEADER_BYTES = sizeof(SceGxmProgram);
// Data files are read forward through one buffer, this much at a time, by this many
// threads (two files at once: one is inflating while the other waits for the card).
constexpr size_t READ_BLOCK = 8u << 20;
constexpr unsigned SEARCH_THREADS = 2;
// A stream is fed and drained this much at a time.
constexpr size_t INFLATE_BLOCK = 256u << 10;
// Until a stream has used this much of the file, its start stays in the buffer, so the
// search can go on from the next byte when it turns out not to be a stream.
constexpr uint64_t STREAM_RETRY_BYTES = 2u << 20;

// prepare-found.dat: the programs the last search found, for the same game files.
constexpr uint32_t FOUND_MAGIC = 0x46505856; // "VXPF"
constexpr uint32_t FOUND_FORMAT = 1;

// What a search thread saw, for the log: where programs were looked for and why
// candidates were turned down.
struct ScanStats {
    int files = 0, executables = 0, segments = 0, encrypted_segments = 0, media_skipped = 0;
    uint64_t bytes = 0;
    int streams = 0;
    uint64_t inflated = 0;
    int unity_files = 0, unity_blobs = 0;
    int signatures = 0, bad_version = 0, bad_size = 0, bad_offsets = 0, bad_tables = 0;

    void count(int verdict_signature, int version, int size, int offsets, int tables) {
        signatures += verdict_signature;
        bad_version += version;
        bad_size += size;
        bad_offsets += offsets;
        bad_tables += tables;
    }
    ScanStats &operator+=(const ScanStats &other) {
        files += other.files;
        executables += other.executables;
        segments += other.segments;
        encrypted_segments += other.encrypted_segments;
        media_skipped += other.media_skipped;
        bytes += other.bytes;
        streams += other.streams;
        inflated += other.inflated;
        unity_files += other.unity_files;
        unity_blobs += other.unity_blobs;
        count(other.signatures, other.bad_version, other.bad_size, other.bad_offsets, other.bad_tables);
        return *this;
    }
};

struct Candidate {
    fs::path path;
    std::string relative;
    uint64_t size = 0;
    bool executable = false;
};

uint32_t read_u32(const uint8_t *p) {
    uint32_t value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

std::string lower_extension(const fs::path &path) {
    std::string ext = fs_utils::path_to_utf8(path.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

// Files that hold only sound, video, pictures or fonts, by name; they are not read.
bool media_extension(const std::string &ext) {
    static const std::set<std::string> media = {
        ".at3", ".at9", ".wav", ".ogg", ".mp3", ".aac", ".m4a", ".vag", ".wem", ".bnk", ".awb", ".acb", ".xwb", ".xsb", ".fsb",
        ".mp4", ".m4v", ".usm", ".pss", ".pam", ".bik", ".bk2", ".m2v", ".avi", ".webm",
        ".png", ".jpg", ".jpeg", ".bmp", ".tga", ".gim", ".gxt", ".dds", ".ttf", ".otf", ".pgf", ".pvf",
        ".ress", ".resource" // Unity's textures and sound, streamed beside its asset files
    };
    return media.contains(ext);
}

// The same by their first bytes: Wwise packages and banks, CRI video and sound, RIFF
// (WAV, AT9), Ogg, PNG, JPEG, FMOD banks, MP4.
bool media_magic(const uint8_t *p, size_t avail) {
    if (avail < 12)
        return false;
    for (const char *magic : { "AKPK", "BKHD", "CRID", "RIFF", "OggS", "\x89PNG", "AFS2", "@UTF", "FSB5" }) {
        if (std::memcmp(p, magic, 4) == 0)
            return true;
    }
    return (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) || std::memcmp(p + 4, "ftyp", 4) == 0;
}

std::vector<fs::path> game_dirs(const fs::path &vita_fs_path, const std::string &app_path) {
    std::vector<fs::path> dirs;
    for (const char *root : { "ux0/app", "ux0/patch" }) {
        const fs::path dir = vita_fs_path / root / app_path;
        std::error_code ec;
        if (fs::is_directory(dir, ec))
            dirs.push_back(dir);
    }
    return dirs;
}

// Every file of the game but its sound, video and pictures: executables first, then
// loose .gxp files, then the rest from the smallest up, so archives come last.
std::vector<Candidate> candidates(const fs::path &vita_fs_path, const std::string &app_path) {
    std::vector<Candidate> executables, data;
    for (const fs::path &dir : game_dirs(vita_fs_path, app_path)) {
        std::error_code ec;
        fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            const fs::directory_entry &entry = *it;
            std::error_code type_ec;
            if (entry.is_directory(type_ec)) {
                const std::string name = fs_utils::path_to_utf8(entry.path().filename());
                if (name == "sce_sys" || name == "sce_pfs")
                    it.disable_recursion_pending();
                continue;
            }
            if (!entry.is_regular_file(type_ec))
                continue;
            const uint64_t size = entry.file_size(type_ec);
            if (type_ec || size < sizeof(SceGxmProgram))
                continue;
            const std::string ext = lower_extension(entry.path());
            if (media_extension(ext))
                continue;
            Candidate candidate;
            candidate.path = entry.path();
            candidate.relative = fs_utils::path_to_utf8(fs::relative(entry.path(), dir.parent_path().parent_path(), type_ec));
            candidate.size = size;
            candidate.executable = (ext == ".bin" || ext == ".self" || ext == ".suprx" || ext == ".sprx") && size <= MAX_EXECUTABLE_BYTES;
            (candidate.executable ? executables : data).push_back(std::move(candidate));
        }
    }

    const auto by_path = [](const Candidate &a, const Candidate &b) { return a.relative < b.relative; };
    std::sort(executables.begin(), executables.end(), by_path);
    std::sort(data.begin(), data.end(), [](const Candidate &a, const Candidate &b) {
        const bool a_gxp = lower_extension(a.path) == ".gxp", b_gxp = lower_extension(b.path) == ".gxp";
        if (a_gxp != b_gxp)
            return a_gxp;
        return a.size != b.size ? a.size < b.size : a.relative < b.relative;
    });
    std::vector<Candidate> chosen = std::move(executables);
    std::move(data.begin(), data.end(), std::back_inserter(chosen));
    return chosen;
}

bool read_file(const fs::path &path, std::vector<uint8_t> &out) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
        return false;
    const auto size = static_cast<std::streamoff>(file.tellg());
    if (size <= 0)
        return false;
    out.resize(static_cast<size_t>(size));
    file.seekg(0);
    return static_cast<bool>(file.read(reinterpret_cast<char *>(out.data()), size));
}

template <typename T>
bool read_at(const std::vector<uint8_t> &file, uint64_t offset, T &out) {
    if (offset > file.size() || file.size() - offset < sizeof(T))
        return false;
    std::memcpy(&out, file.data() + offset, sizeof(T));
    return true;
}

// The loadable segments of a SELF (plain segments only; zlib ones inflated) or an ELF.
bool executable_segments(const std::vector<uint8_t> &file, std::vector<std::vector<uint8_t>> &segments, ScanStats &stats) {
    uint32_t magic = 0;
    if (!read_at(file, 0, magic))
        return false;

    if (magic == SCE_MAGIC) {
        SCE_header header{};
        Elf32_Ehdr elf{};
        if (!read_at(file, 0, header) || header.version != 3 || header.header_type != 1 || !read_at(file, header.elf_offset, elf))
            return false;
        for (uint32_t i = 0; i < elf.e_phnum; ++i) {
            Elf32_Phdr phdr{};
            segment_info info{};
            if (!read_at(file, header.phdr_offset + i * sizeof(Elf32_Phdr), phdr) || !read_at(file, header.section_info_offset + i * sizeof(segment_info), info))
                return false;
            if (phdr.p_type != PT_LOAD || phdr.p_filesz == 0)
                continue;
            if (info.encryption != 2) {
                stats.encrypted_segments++;
                continue;
            }
            if (info.offset > file.size() || info.length > file.size() - info.offset)
                continue;
            if (info.compression == 2) {
                std::vector<uint8_t> segment(phdr.p_filesz);
                mz_ulong length = phdr.p_filesz;
                if (mz_uncompress(segment.data(), &length, file.data() + info.offset, static_cast<mz_ulong>(info.length)) == MZ_OK) {
                    segment.resize(length);
                    segments.push_back(std::move(segment));
                }
            } else {
                const uint64_t length = std::min<uint64_t>(info.length, phdr.p_filesz);
                segments.emplace_back(file.begin() + info.offset, file.begin() + info.offset + length);
            }
        }
        return true;
    }

    if (magic == ELF_MAGIC) {
        Elf32_Ehdr elf{};
        if (!read_at(file, 0, elf))
            return false;
        for (uint32_t i = 0; i < elf.e_phnum; ++i) {
            Elf32_Phdr phdr{};
            if (!read_at(file, elf.e_phoff + i * sizeof(Elf32_Phdr), phdr))
                return false;
            if (phdr.p_type != PT_LOAD || phdr.p_filesz == 0 || phdr.p_offset > file.size() || phdr.p_filesz > file.size() - phdr.p_offset)
                continue;
            segments.emplace_back(file.begin() + phdr.p_offset, file.begin() + phdr.p_offset + phdr.p_filesz);
        }
        return true;
    }
    return false;
}

// A GXP program at p, with avail bytes there: every offset its header gives stays
// inside the program, so the translator never reads past the copy made of it.
// incomplete: a good header whose program runs past avail.
enum class Plausible { yes, incomplete, no_magic, bad_version, bad_size, bad_offsets, bad_tables };

// The tables the translator walks, checked in a whole program: each lies inside it at
// its count, every parameter has a category the Vita has and a name that ends inside,
// and texture units stay below the Vita's 16. Data that only looks like a program fails
// here; the translator itself trusts what it is given (a parameter name outside the
// program crashed Sonic & All-Stars Racing Transformed's first start).
bool well_formed(const uint8_t *p, const SceGxmProgram &header) {
    const uint64_t size = header.size;
    const auto table = [&](size_t field, uint32_t offset, uint64_t count, uint64_t entry, uint64_t limit) {
        return count <= limit && field + uint64_t(offset) + count * entry <= size;
    };
    const auto read = [&](uint64_t at, auto &out) {
        std::memcpy(&out, p + at, sizeof(out));
    };

    // Varyings: the translator reads them in every program, through a pointer that is
    // null when the offset is 0.
    const size_t varyings_field = offsetof(SceGxmProgram, varyings_offset);
    if (header.varyings_offset == 0 || !table(varyings_field, header.varyings_offset, 1, sizeof(SceGxmProgramVertexVaryings), 1))
        return false;
    const uint64_t varyings_at = varyings_field + header.varyings_offset;
    SceGxmProgramVertexVaryings varyings;
    read(varyings_at, varyings);
    if (header.is_fragment() && varyings.varyings_count) {
        const size_t outputs_field = varyings_at + offsetof(SceGxmProgramVertexVaryings, vertex_outputs1);
        if (varyings.vertex_outputs1 == 0 || !table(outputs_field, varyings.vertex_outputs1, varyings.varyings_count, sizeof(SceGxmProgramAttributeDescriptor), 64))
            return false;
        for (uint32_t i = 0; i < varyings.varyings_count; ++i) {
            SceGxmProgramAttributeDescriptor descriptor;
            read(outputs_field + varyings.vertex_outputs1 + i * sizeof(descriptor), descriptor);
            if ((descriptor.attribute_info & 0x40F) != 0xF && descriptor.resource_index >= SCE_GXM_MAX_TEXTURE_UNITS)
                return false;
        }
    }

    const size_t parameters_field = offsetof(SceGxmProgram, parameters_offset);
    if (header.parameter_count && (header.parameters_offset == 0 || !table(parameters_field, header.parameters_offset, header.parameter_count, sizeof(SceGxmProgramParameter), 4096)))
        return false;
    for (uint32_t i = 0; i < header.parameter_count; ++i) {
        const uint64_t at = parameters_field + header.parameters_offset + uint64_t(i) * sizeof(SceGxmProgramParameter);
        SceGxmProgramParameter parameter;
        read(at, parameter);
        if (parameter.category > SCE_GXM_PARAMETER_CATEGORY_UNIFORM_BUFFER)
            return false;
        if (parameter.category == SCE_GXM_PARAMETER_CATEGORY_SAMPLER && parameter.resource_index >= SCE_GXM_MAX_TEXTURE_UNITS)
            return false;
        const int64_t name = int64_t(at) + parameter.name_offset;
        if (name < 0 || uint64_t(name) >= size || !std::memchr(p + name, 0, std::min<uint64_t>(size - name, 1024)))
            return false;
    }

    if (!table(offsetof(SceGxmProgram, uniform_buffer_offset), header.uniform_buffer_offset, header.uniform_buffer_count, sizeof(SceGxmUniformBufferInfo), 256)
        || !table(offsetof(SceGxmProgram, texture_buffer_dependent_sampler_offset), header.texture_buffer_dependent_sampler_offset,
            header.texture_buffer_dependent_sampler_count, sizeof(SceGxmDependentSampler), 256)
        || !table(offsetof(SceGxmProgram, container_offset), header.container_offset, header.container_count, sizeof(SceGxmProgramParameterContainer), 64)
        || !table(offsetof(SceGxmProgram, literal_buffer_data_offset), header.literal_buffer_data_offset, 0, 1, 0)
        || !table(offsetof(SceGxmProgram, secondary_program_offset), header.secondary_program_offset, header.secondary_program_instr_count, 8, 1u << 20))
        return false;

    const size_t samplers_field = offsetof(SceGxmProgram, dependent_sampler_offset);
    if (!table(samplers_field, header.dependent_sampler_offset, header.dependent_sampler_count, sizeof(SceGxmDependentSampler), 256))
        return false;
    for (uint32_t i = 0; i < header.dependent_sampler_count; ++i) {
        SceGxmDependentSampler sampler;
        read(samplers_field + header.dependent_sampler_offset + i * sizeof(sampler), sampler);
        if (sampler.resource_index_layout_offset / 4 >= SCE_GXM_MAX_TEXTURE_UNITS)
            return false;
    }
    return true;
}

Plausible plausible_program(const uint8_t *p, size_t avail) {
    SceGxmProgram header{};
    if (avail < sizeof(header))
        return Plausible::no_magic;
    std::memcpy(&header, p, sizeof(header));
    if (header.magic != GXP_MAGIC)
        return Plausible::no_magic;
    if (header.major_version != 1 || header.minor_version < 4 || header.minor_version > 15)
        return Plausible::bad_version;
    if (header.size < sizeof(SceGxmProgram) || header.size > MAX_PROGRAM_BYTES)
        return Plausible::bad_size;
    if (header.parameter_count > 4096 || header.literals_count > (1u << 16) || header.primary_program_instr_count > (1u << 20))
        return Plausible::bad_offsets;

    const uint64_t size = header.size;
    const auto within = [size](size_t field, uint32_t offset, uint64_t extent) {
        return offset == 0 || field + offset + extent <= size;
    };
    const bool inside = within(offsetof(SceGxmProgram, parameters_offset), header.parameters_offset, uint64_t(header.parameter_count) * sizeof(SceGxmProgramParameter))
        && within(offsetof(SceGxmProgram, varyings_offset), header.varyings_offset, 0)
        && within(offsetof(SceGxmProgram, primary_program_offset), header.primary_program_offset, uint64_t(header.primary_program_instr_count) * 8)
        && within(offsetof(SceGxmProgram, secondary_program_offset), header.secondary_program_offset, 0)
        && within(offsetof(SceGxmProgram, secondary_program_offset_end), header.secondary_program_offset_end, 0)
        && within(offsetof(SceGxmProgram, literals_offset), header.literals_offset, uint64_t(header.literals_count) * 8)
        && within(offsetof(SceGxmProgram, uniform_buffer_offset), header.uniform_buffer_offset, 0)
        && within(offsetof(SceGxmProgram, dependent_sampler_offset), header.dependent_sampler_offset, 0)
        && within(offsetof(SceGxmProgram, container_offset), header.container_offset, 0);
    // sampler_query_info_offset is not checked: nothing reads it, and real programs
    // carry values past their end there.
    if (!inside)
        return Plausible::bad_offsets;
    if (size > avail)
        return Plausible::incomplete;
    return well_formed(p, header) ? Plausible::yes : Plausible::bad_tables;
}

// The programs found, by all search threads: each new one goes to the translators at
// once (when there is a feed) and to prepare-found.dat. Until that file is open (and
// without one) they are kept here; a search writes them to it as it finds them, so
// they are not all in memory at once (tens of thousands in some games).
struct Found {
    renderer::ShaderPrepareFeed *feed = nullptr;
    std::mutex mutex;
    std::set<Sha256Hash> seen;
    std::vector<std::vector<uint32_t>> programs;
    std::ofstream *file = nullptr;
    bool keep = true; // false while a found list is read back: it is on file already
    uint32_t count = 0;
    int accepted = 0, duplicates = 0, from_streams = 0;

    bool stopped() const {
        return feed && feed->stop.load(std::memory_order_relaxed);
    }

    // With the mutex held.
    void store(const std::vector<uint32_t> &words, uint32_t size) {
        count++;
        if (file) {
            file->write(reinterpret_cast<const char *>(&size), sizeof(size));
            file->write(reinterpret_cast<const char *>(words.data()), size);
        } else if (keep) {
            programs.push_back(words);
        }
    }

    void take(const uint8_t *program, uint32_t size, bool from_stream) {
        const Sha256Hash hash = sha256(program, size);
        std::vector<uint32_t> words;
        {
            std::lock_guard lock(mutex);
            accepted++;
            if (!seen.insert(hash).second) {
                duplicates++;
                return;
            }
            from_streams += from_stream;
            // Word-aligned for SceGxmProgram, with zeroed slack after the program.
            words.assign((size + 3) / 4 + 4, 0);
            std::memcpy(words.data(), program, size);
            store(words, size);
        }
        if (feed)
            feed->add(std::move(words));
    }

    // Programs found before the search (in the loaded modules).
    void add_known(std::vector<uint32_t> words) {
        const auto *program = reinterpret_cast<const SceGxmProgram *>(words.data());
        {
            std::lock_guard lock(mutex);
            if (!seen.insert(sha256(program, program->size)).second)
                return;
            store(words, program->size);
        }
        // Outside the lock: the feed makes the caller wait while the translators are behind.
        if (feed)
            feed->add(std::move(words));
    }
};

void count(ScanStats &stats, Plausible verdict) {
    stats.count(verdict != Plausible::no_magic, verdict == Plausible::bad_version,
        verdict == Plausible::bad_size || verdict == Plausible::incomplete, verdict == Plausible::bad_offsets,
        verdict == Plausible::bad_tables);
}

// Takes the programs in length bytes at data. Unless final, a program that runs past
// the end, or a header that may, waits for more bytes: the result is where the next
// scan of these bytes has to start (length when nothing waits).
size_t scan_block(const uint8_t *data, size_t length, bool final, bool from_stream, Found &found, ScanStats &stats) {
    static constexpr uint8_t MAGIC[4] = { 'G', 'X', 'P', 0 };
    size_t offset = 0;
    while (offset < length && !found.stopped()) {
        const auto *hit = static_cast<const uint8_t *>(std::memchr(data + offset, 'G', length - offset));
        if (!hit)
            return length;
        const size_t position = hit - data;
        if (length - position < HEADER_BYTES) {
            if (!final && std::memcmp(hit, MAGIC, std::min<size_t>(length - position, 4)) == 0)
                return position;
            offset = position + 1;
            continue;
        }
        const Plausible verdict = plausible_program(hit, length - position);
        if (verdict == Plausible::incomplete && !final)
            return position;
        count(stats, verdict);
        if (verdict != Plausible::yes) {
            offset = position + 1;
            continue;
        }
        const uint32_t size = read_u32(hit + offsetof(SceGxmProgram, size));
        found.take(hit, size, from_stream);
        offset = position + size;
    }
    return length;
}

// The output of zlib and gzip streams, inflated straight into its buffer and scanned as
// it comes. Streams that follow one another in a file make one run (archives that
// compress big entries in blocks), so a program split between two blocks is found.
class OutputScanner {
public:
    OutputScanner(Found &found, ScanStats &stats)
        : found(found)
        , stats(stats) {}

    // Room for n more bytes, written there and then handed over with produced().
    uint8_t *space(size_t n) {
        if (buffer.size() < length + n)
            buffer.resize(length + n);
        return buffer.data() + length;
    }

    void produced(size_t n) {
        length += n;
        drain(false);
    }

    void finish() {
        drain(true);
        length = 0;
    }

private:
    void drain(bool final) {
        const size_t resume = scan_block(buffer.data(), length, final, true, found, stats);
        if (resume) {
            std::memmove(buffer.data(), buffer.data() + resume, length - resume);
            length -= resume;
        }
    }

    Found &found;
    ScanStats &stats;
    std::vector<uint8_t> buffer;
    size_t length = 0;
};

std::FILE *open_file(const fs::path &path) {
#ifdef _WIN32
    std::FILE *file = _wfopen(path.c_str(), L"rb");
#else
    std::FILE *file = std::fopen(path.c_str(), "rb");
#endif
    // The window reads big blocks; a stdio buffer would only copy them once more.
    if (file)
        std::setvbuf(file, nullptr, _IONBF, 0);
    return file;
}

// A data file read forward through one buffer that keeps what the scan still needs.
class FileWindow {
public:
    FileWindow(std::FILE *file, uint64_t size)
        : file(file)
        , file_size(size) {}
    ~FileWindow() {
        std::fclose(file);
    }
    FileWindow(const FileWindow &) = delete;
    FileWindow &operator=(const FileWindow &) = delete;

    // Makes the bytes from pos on available, want of them where the file has that many,
    // and lets go of the bytes before keep (base <= keep <= pos). Returns how many bytes
    // from pos are in the buffer.
    size_t need(uint64_t keep, uint64_t pos, size_t want) {
        if (keep < base || pos < keep || pos > base + length)
            return 0;
        const uint64_t until = std::min<uint64_t>(pos + want, file_size);
        if (until > base + length) {
            const size_t drop = static_cast<size_t>(keep - base);
            if (drop) {
                std::memmove(buffer.data(), buffer.data() + drop, length - drop);
                base += drop;
                length -= drop;
            }
            const size_t needed = static_cast<size_t>(until - base);
            if (buffer.size() < needed)
                buffer.resize((needed + READ_BLOCK - 1) / READ_BLOCK * READ_BLOCK);
            const size_t room = static_cast<size_t>(std::min<uint64_t>(buffer.size() - length, file_size - (base + length)));
            const size_t got = std::fread(buffer.data() + length, 1, room, file);
            length += got;
            read += got;
            if (got < room)
                file_size = base + length;
        }
        return static_cast<size_t>(base + length - pos);
    }

    const uint8_t *at(uint64_t pos) const {
        return buffer.data() + (pos - base);
    }

    uint64_t bytes_read() const {
        return read;
    }

private:
    std::FILE *file;
    uint64_t file_size;
    std::vector<uint8_t> buffer = std::vector<uint8_t>(READ_BLOCK);
    uint64_t base = 0, read = 0;
    size_t length = 0;
};

// A deflate block header that can be real: not the reserved type, and a stored block's
// length matching its complement.
bool deflate_start(const uint8_t *p, size_t avail) {
    if (avail < 5)
        return false;
    const int type = (p[0] >> 1) & 3;
    if (type == 3)
        return false;
    if (type == 0)
        return ((p[1] | p[2] << 8) ^ (p[3] | p[4] << 8)) == 0xFFFF;
    return true;
}

// zlib with a 32 KiB window and no preset dictionary (78 01, 78 5E, 78 9C, 78 DA).
bool zlib_start(const uint8_t *p, size_t avail) {
    return avail >= 8 && p[0] == 0x78 && (p[1] == 0x01 || p[1] == 0x5E || p[1] == 0x9C || p[1] == 0xDA) && deflate_start(p + 2, avail - 2);
}

// The length of the gzip header at p, or 0.
size_t gzip_header(const uint8_t *p, size_t avail) {
    if (avail < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8 || (p[3] & 0xE0))
        return 0;
    const uint8_t flags = p[3];
    size_t at = 10;
    if (flags & 4)
        at += 2 + (p[10] | p[11] << 8);
    for (const uint8_t text : { uint8_t(8), uint8_t(16) }) { // name, comment
        if (!(flags & text))
            continue;
        const void *end = at < avail ? std::memchr(p + at, 0, std::min<size_t>(avail - at, 1024)) : nullptr;
        if (!end)
            return 0;
        at = static_cast<const uint8_t *>(end) - p + 1;
    }
    if (flags & 2)
        at += 2;
    return at < avail && deflate_start(p + at, avail - at) ? at : 0;
}

class Inflater {
public:
    Inflater() {
        mz_inflateInit2(&zlib, MZ_DEFAULT_WINDOW_BITS);
        mz_inflateInit2(&raw, -MZ_DEFAULT_WINDOW_BITS);
    }
    ~Inflater() {
        mz_inflateEnd(&zlib);
        mz_inflateEnd(&raw);
    }
    Inflater(const Inflater &) = delete;
    Inflater &operator=(const Inflater &) = delete;

    struct Result {
        bool stream = false;
        uint64_t end = 0; // where the stream ended, or how far it was read
    };

    // Inflates the stream that may start at pos (after a gzip header of header bytes)
    // into out.
    Result run(FileWindow &window, uint64_t pos, size_t header, bool gzip, OutputScanner &out, ScanStats &stats, const std::atomic<bool> &stop) {
        mz_stream &stream = gzip ? raw : zlib;
        mz_inflateReset(&stream);
        uint64_t in = pos + header, produced = 0;
        for (;;) {
            const uint64_t keep = in - pos < STREAM_RETRY_BYTES ? pos : in;
            const size_t avail = window.need(keep, in, INFLATE_BLOCK);
            if (avail == 0 || stop.load(std::memory_order_relaxed))
                return { false, in };
            stream.next_in = window.at(in);
            stream.avail_in = static_cast<unsigned>(std::min(avail, INFLATE_BLOCK));
            const unsigned given = stream.avail_in;
            int status;
            size_t got = 0;
            do {
                stream.next_out = out.space(INFLATE_BLOCK);
                stream.avail_out = static_cast<unsigned>(INFLATE_BLOCK);
                status = mz_inflate(&stream, MZ_NO_FLUSH);
                const size_t now = INFLATE_BLOCK - stream.avail_out;
                out.produced(now);
                got += now;
            } while (status == MZ_OK && stream.avail_out == 0);
            const unsigned used = given - stream.avail_in;
            in += used;
            produced += got;
            if (status == MZ_STREAM_END) {
                stats.streams++;
                stats.inflated += produced;
                return { true, in + (gzip ? 8 : 0) };
            }
            if ((status != MZ_OK && status != MZ_BUF_ERROR) || (used == 0 && got == 0))
                return { false, in };
        }
    }

private:
    mz_stream zlib{}, raw{};
};

// Moves the search's progress on as a thread gets through a file.
struct Progress {
    std::atomic<uint64_t> &done;
    uint64_t reported = 0;

    void at(uint64_t pos) {
        if (pos > reported + (1u << 20)) {
            done.fetch_add(pos - reported, std::memory_order_relaxed);
            reported = pos;
        }
    }
    void end(uint64_t size) {
        if (size > reported)
            done.fetch_add(size - reported, std::memory_order_relaxed);
        reported = size;
    }
};

// An LZ4 block (no frame) into exactly dlen bytes; false at anything out of place.
bool lz4_block(const uint8_t *src, size_t slen, uint8_t *dst, size_t dlen) {
    size_t i = 0, o = 0;
    const auto length = [&](size_t &n) {
        uint8_t b;
        do {
            if (i >= slen)
                return false;
            b = src[i++];
            n += b;
        } while (b == 255);
        return true;
    };
    while (i < slen) {
        const uint8_t token = src[i++];
        size_t literals = token >> 4;
        if (literals == 15 && !length(literals))
            return false;
        if (literals > slen - i || literals > dlen - o)
            return false;
        std::memcpy(dst + o, src + i, literals);
        i += literals;
        o += literals;
        if (i == slen)
            break; // the last sequence is literals only
        if (slen - i < 2)
            return false;
        const size_t back = src[i] | src[i + 1] << 8;
        i += 2;
        size_t match = token & 15;
        if (back == 0 || back > o || (match == 15 && !length(match)))
            return false;
        match += 4;
        if (match > dlen - o)
            return false;
        for (size_t k = 0; k < match; k++, o++)
            dst[o] = dst[o - back];
    }
    return o == dlen;
}

// A Unity serialized file (its asset files: *.assets, level*, globalgamemanagers):
// big-endian header, format 9 to 21 with the file's size in 32 bits, 22 on in 64.
bool unity_serialized(const uint8_t *p, size_t avail, uint64_t size) {
    if (avail < 48)
        return false;
    const auto be32 = [p](size_t at) { return uint32_t(p[at]) << 24 | uint32_t(p[at + 1]) << 16 | uint32_t(p[at + 2]) << 8 | p[at + 3]; };
    const uint32_t version = be32(8);
    if (version >= 9 && version <= 21)
        return be32(4) == size;
    if (version >= 22 && version <= 40)
        return (uint64_t(be32(24)) << 32 | be32(28)) == size;
    return false;
}

// Unity keeps a Shader's programs for each platform LZ4-compressed in one blob, after
// four arrays of one length: its platforms, the offsets, compressed and decompressed
// lengths of their parts. Found by that shape (any Unity version since 5.5, no type
// tree needed), each part is decompressed and its GXP programs taken.
void scan_unity_blobs(const std::vector<uint8_t> &file, Found &found, ScanStats &stats) {
    const auto u32 = [&file](size_t at) {
        uint32_t v;
        std::memcpy(&v, file.data() + at, sizeof(v));
        return v;
    };
    std::vector<uint8_t> part;
    for (size_t pos = 0; pos + 64 <= file.size() && !found.stopped(); pos += 4) {
        const uint32_t n = u32(pos);
        if (n == 0 || n > 32)
            continue;
        const size_t array = 4 + size_t(n) * 4, blob_at = pos + array * 4;
        if (blob_at + 4 > file.size())
            continue;
        bool shaped = true;
        for (int k = 1; k < 4 && shaped; k++)
            shaped = u32(pos + array * k) == n;
        if (!shaped)
            continue;
        const auto entry = [&](int array_index, uint32_t i) { return u32(pos + array * array_index + 4 + size_t(i) * 4); };
        const uint64_t blob_len = u32(blob_at);
        uint64_t sum = 0;
        for (uint32_t i = 0; i < n; i++)
            sum += entry(2, i);
        if (blob_len == 0 || blob_len != sum || blob_at + 4 + blob_len > file.size())
            continue;
        bool sane = true;
        for (uint32_t i = 0; i < n && sane; i++)
            sane = uint64_t(entry(1, i)) + entry(2, i) <= blob_len && entry(3, i) >= entry(2, i) && entry(3, i) <= (64u << 20);
        if (!sane)
            continue;
        const uint8_t *blob = file.data() + blob_at + 4;
        for (uint32_t i = 0; i < n && !found.stopped(); i++) {
            part.resize(entry(3, i));
            if (!lz4_block(blob + entry(1, i), entry(2, i), part.data(), part.size()))
                continue;
            stats.unity_blobs++;
            stats.inflated += part.size();
            scan_block(part.data(), part.size(), true, true, found, stats);
        }
        pos = blob_at + 4 + ((blob_len + 3) & ~uint64_t(3)) - 4;
    }
}

constexpr uint64_t MAX_UNITY_FILE_BYTES = 512ull << 20;

// A data file: programs stored as they are, and programs inside zlib or gzip streams.
void scan_data_file(const Candidate &candidate, Found &found, ScanStats &stats, Inflater &inflater, Progress &progress, const std::atomic<bool> &stop) {
    std::FILE *handle = open_file(candidate.path);
    if (!handle)
        return;
    FileWindow window(handle, candidate.size);
    size_t avail = window.need(0, 0, READ_BLOCK);
    if (media_magic(window.at(0), avail)) {
        stats.media_skipped++;
        return;
    }
    stats.files++;
    if (candidate.size <= MAX_UNITY_FILE_BYTES && unity_serialized(window.at(0), avail, candidate.size)) {
        // Read whole: programs stored as they are, and the shaders' compressed blobs.
        std::vector<uint8_t> file(candidate.size);
        size_t have = std::min<size_t>(avail, file.size());
        std::memcpy(file.data(), window.at(0), have);
        while (have < file.size() && !stop.load(std::memory_order_relaxed)) {
            const size_t more = window.need(have, have, READ_BLOCK);
            if (more == 0)
                break;
            const size_t take = std::min(more, file.size() - have);
            std::memcpy(file.data() + have, window.at(have), take);
            have += take;
            progress.at(have);
        }
        stats.bytes += window.bytes_read();
        if (have == file.size()) {
            stats.unity_files++;
            scan_block(file.data(), file.size(), true, false, found, stats);
            scan_unity_blobs(file, found, stats);
        }
        return;
    }

    static const std::array<bool, 256> STARTS = [] {
        std::array<bool, 256> starts{};
        starts['G'] = starts[0x78] = starts[0x1F] = true;
        return starts;
    }();
    OutputScanner out(found, stats);
    uint64_t pos = 0, run_end = UINT64_MAX;
    while (!stop.load(std::memory_order_relaxed)) {
        avail = window.need(pos, pos, HEADER_BYTES);
        if (avail < 4)
            break;
        progress.at(pos);
        const uint8_t *p = window.at(pos);
        size_t skip = 0;
        while (skip < avail && !STARTS[p[skip]])
            ++skip;
        if (skip) {
            pos += skip;
            continue;
        }

        avail = window.need(pos, pos, 1024);
        if (p = window.at(pos); p[0] == 'G') {
            if (avail >= HEADER_BYTES && read_u32(p) == GXP_MAGIC) {
                const uint32_t size = read_u32(p + offsetof(SceGxmProgram, size));
                if (size > avail && size <= MAX_PROGRAM_BYTES) {
                    avail = window.need(pos, pos, size);
                    p = window.at(pos);
                }
                const Plausible verdict = plausible_program(p, avail);
                count(stats, verdict);
                if (verdict == Plausible::yes) {
                    found.take(p, size, false);
                    pos += size;
                    continue;
                }
            }
            pos++;
            continue;
        }

        size_t header = 0;
        bool gzip = false;
        if (p[0] == 0x1F)
            gzip = (header = gzip_header(p, avail)) != 0;
        if (!gzip && !zlib_start(p, avail)) {
            pos++;
            continue;
        }
        if (pos != run_end)
            out.finish();
        const Inflater::Result result = inflater.run(window, pos, header, gzip, out, stats, stop);
        if (result.stream) {
            pos = run_end = result.end;
            continue;
        }
        out.finish();
        pos = result.end - pos < STREAM_RETRY_BYTES ? pos + 1 : result.end;
    }
    out.finish();
    stats.bytes += window.bytes_read();
}

void scan_executable(const Candidate &candidate, Found &found, ScanStats &stats, Inflater &inflater, Progress &progress, const std::atomic<bool> &stop) {
    uint32_t magic = 0;
    if (std::FILE *file = open_file(candidate.path)) {
        const bool read = std::fread(&magic, sizeof(magic), 1, file) == 1;
        std::fclose(file);
        if (!read)
            return;
    }
    if (magic != SCE_MAGIC && magic != ELF_MAGIC) {
        scan_data_file(candidate, found, stats, inflater, progress, stop);
        return;
    }
    std::vector<uint8_t> file;
    if (!read_file(candidate.path, file))
        return;
    stats.files++;
    stats.bytes += file.size();
    std::vector<std::vector<uint8_t>> segments;
    if (executable_segments(file, segments, stats)) {
        stats.executables++;
        stats.segments += static_cast<int>(segments.size());
        for (const auto &segment : segments)
            scan_block(segment.data(), segment.size(), true, false, found, stats);
    }
}

bool load_found(const fs::path &path, const std::string &signature, Found &found) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;
    uint32_t header[3]{};
    if (!file.read(reinterpret_cast<char *>(header), sizeof(header)) || header[0] != FOUND_MAGIC || header[1] != FOUND_FORMAT || header[2] > 4096)
        return false;
    std::string stored(header[2], '\0');
    uint32_t count = 0;
    if (!file.read(stored.data(), stored.size()) || stored != signature || !file.read(reinterpret_cast<char *>(&count), sizeof(count)))
        return false;
    const auto programs_start = file.tellg();
    // Read twice: once to check every program, then to hand them over one at a time
    // (a list of tens of thousands was read whole into memory, then copied).
    for (const bool hand_over : { false, true }) {
        file.clear();
        file.seekg(programs_start);
        found.keep = false;
        for (uint32_t i = 0; i < count; ++i) {
            if (found.stopped())
                return false;
            uint32_t size = 0;
            if (!file.read(reinterpret_cast<char *>(&size), sizeof(size)) || size < HEADER_BYTES || size > MAX_PROGRAM_BYTES) {
                found.keep = true;
                return false;
            }
            std::vector<uint32_t> words((size + 3) / 4 + 4, 0);
            if (!file.read(reinterpret_cast<char *>(words.data()), size)
                || plausible_program(reinterpret_cast<const uint8_t *>(words.data()), size) != Plausible::yes) {
                found.keep = true;
                return false;
            }
            if (hand_over)
                found.add_known(std::move(words));
        }
    }
    return true;
}

// programs-seen.dat (renderer/src/shaders.cpp): what the game had translated in its
// earlier runs, kept as it was. Returns how many it holds.
int load_seen(const fs::path &path, Found &found) {
    std::ifstream file(path, std::ios::binary);
    int count = 0;
    Sha256Hash hash{};
    uint32_t size = 0;
    while (!found.stopped() && file.read(reinterpret_cast<char *>(hash.data()), hash.size()) && file.read(reinterpret_cast<char *>(&size), sizeof(size))) {
        if (size < HEADER_BYTES || size > MAX_PROGRAM_BYTES)
            break;
        std::vector<uint32_t> words((size + 3) / 4 + 4, 0);
        if (!file.read(reinterpret_cast<char *>(words.data()), size))
            break;
        if (plausible_program(reinterpret_cast<const uint8_t *>(words.data()), size) != Plausible::yes)
            continue;
        found.add_known(std::move(words));
        count++;
    }
    return count;
}

// prepare-found.dat is written as the search goes, under another name (made complete
// and renamed when the search ends whole, removed when it does not).
fs::path found_partial_path(const fs::path &path) {
    fs::path partial = path;
    partial += ".part";
    return partial;
}

std::streamoff begin_found(std::ofstream &file, const fs::path &path, const std::string &signature, Found &found) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    file.open(found_partial_path(path), std::ios::binary | std::ios::trunc);
    const uint32_t header[3] = { FOUND_MAGIC, FOUND_FORMAT, static_cast<uint32_t>(signature.size()) };
    file.write(reinterpret_cast<const char *>(header), sizeof(header));
    file.write(signature.data(), signature.size());
    const std::streamoff count_at = file.tellp();
    const uint32_t count = 0; // written at the end
    file.write(reinterpret_cast<const char *>(&count), sizeof(count));
    std::lock_guard lock(found.mutex);
    for (const auto &words : found.programs) {
        const uint32_t size = reinterpret_cast<const SceGxmProgram *>(words.data())->size;
        file.write(reinterpret_cast<const char *>(&size), sizeof(size));
        file.write(reinterpret_cast<const char *>(words.data()), size);
    }
    found.programs.clear();
    found.programs.shrink_to_fit();
    found.file = &file;
    return count_at;
}

void end_found(std::ofstream &file, const fs::path &path, std::streamoff count_at, Found &found, bool whole) {
    {
        std::lock_guard lock(found.mutex);
        found.file = nullptr;
    }
    if (whole) {
        file.seekp(count_at);
        file.write(reinterpret_cast<const char *>(&found.count), sizeof(found.count));
    }
    file.close();
    std::error_code ec;
    if (whole && !file.fail()) {
        fs::remove(path, ec);
        fs::rename(found_partial_path(path), path, ec);
        if (!ec)
            return;
    }
    if (whole)
        LOG_WARN("Failed to write the shader search's list {}", fs_utils::path_to_utf8(path));
    fs::remove(found_partial_path(path), ec);
}

} // namespace

std::string game_shader_file_list(const fs::path &vita_fs_path, const std::string &app_path) {
    std::string text;
    for (const Candidate &candidate : candidates(vita_fs_path, app_path))
        text += candidate.relative + '\t' + std::to_string(candidate.size) + '\n';
    return text;
}

std::string game_shader_signature(const std::string &file_list) {
    if (file_list.empty())
        return {};
    const std::string text = "shader-prepare 3\n" + file_list;
    return hex_string(sha256(text.data(), text.size()));
}

std::string game_shader_signature(const fs::path &vita_fs_path, const std::string &app_path) {
    return game_shader_signature(game_shader_file_list(vita_fs_path, app_path));
}

std::vector<std::vector<uint32_t>> find_programs_in_memory(const std::vector<std::pair<const uint8_t *, size_t>> &ranges) {
    Found found;
    ScanStats stats;
    for (const auto &[data, size] : ranges)
        scan_block(data, size, true, false, found, stats);
    return std::move(found.programs);
}

void search_game_shaders(const fs::path &vita_fs_path, const std::string &app_path, const std::string &signature,
    const fs::path &found_path, const fs::path &seen_path, const std::vector<std::vector<uint32_t>> &loaded,
    renderer::ShaderPrepareFeed &feed) {
    Found found;
    found.feed = &feed;
    // What the game translated in its earlier runs comes first: after a new shader
    // version these are the programs it made as it ran, which no file holds.
    const int seen = load_seen(seen_path, found);
    if (found.stopped())
        return;
    if (load_found(found_path, signature, found)) {
        LOG_INFO("Shader preparation: {} programs from the last search of {}'s files and its earlier runs ({} seen before)",
            found.count, app_path, seen);
        return;
    }
    if (found.stopped())
        return;
    std::ofstream found_file;
    const std::streamoff count_at = begin_found(found_file, found_path, signature, found);
    for (const auto &words : loaded) {
        if (found.stopped())
            break;
        found.add_known(words);
    }

    const auto start = std::chrono::steady_clock::now();
    std::vector<Candidate> files = candidates(vita_fs_path, app_path);
    uint64_t total = 0;
    for (const Candidate &candidate : files)
        total += candidate.size;
    feed.bytes_total = total;
    feed.bytes_done = 0;

    // Executables and the small files first, on this thread; then the rest, the biggest
    // first, shared out between the search threads.
    const auto big = std::stable_partition(files.begin(), files.end(), [](const Candidate &c) { return c.executable || c.size < READ_BLOCK; });
    std::stable_sort(big, files.end(), [](const Candidate &a, const Candidate &b) { return a.size > b.size; });
    std::atomic<size_t> next{ static_cast<size_t>(big - files.begin()) };

    std::vector<ScanStats> stats(SEARCH_THREADS);
    const auto search = [&](unsigned index, bool small_files) {
        Inflater inflater;
        const auto scan = [&](const Candidate &candidate) {
            Progress progress{ feed.bytes_done };
            if (candidate.executable)
                scan_executable(candidate, found, stats[index], inflater, progress, feed.stop);
            else
                scan_data_file(candidate, found, stats[index], inflater, progress, feed.stop);
            progress.end(candidate.size);
        };
        if (small_files) {
            for (auto it = files.begin(); it != big && !feed.stop.load(std::memory_order_relaxed); ++it)
                scan(*it);
        }
        for (size_t i = next++; i < files.size() && !feed.stop.load(std::memory_order_relaxed); i = next++)
            scan(files[i]);
    };
    std::vector<std::thread> helpers;
    for (unsigned i = 1; i < SEARCH_THREADS; ++i) {
        helpers.emplace_back([&, i] {
            switch_pin_to_app_cores("shader search thread");
            search(i, false);
        });
    }
    search(0, true);
    for (auto &thread : helpers)
        thread.join();

    ScanStats all;
    for (const ScanStats &part : stats)
        all += part;
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    LOG_INFO("Shader preparation: {} programs found in {}'s files and earlier runs in {:.1f} s ({} seen in earlier runs, {} from its loaded modules): {} files read "
             "({} MiB, {:.0f} MiB/s; {} executables, {} segments, {} encrypted segments skipped; {} sound, video or picture files skipped); "
             "{} zlib or gzip streams and {} Unity shader blobs in {} Unity files inflated ({} MiB); {} GXP signatures: {} taken ({} repeats, {} from streams), {} bad version, "
             "{} bad size, {} offsets outside, {} tables not well formed{}",
        found.count, app_path, seconds, seen, loaded.size(), all.files, all.bytes >> 20, seconds > 0 ? (all.bytes >> 20) / seconds : 0.0,
        all.executables, all.segments, all.encrypted_segments, all.media_skipped, all.streams, all.unity_blobs, all.unity_files,
        all.inflated >> 20, all.signatures,
        found.accepted, found.duplicates, found.from_streams, all.bad_version, all.bad_size, all.bad_offsets, all.bad_tables,
        feed.stop.load() ? "; stopped before the end" : "");
    end_found(found_file, found_path, count_at, found, !feed.stop.load());
}

} // namespace app
