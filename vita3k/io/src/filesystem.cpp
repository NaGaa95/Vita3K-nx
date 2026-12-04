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

#include <io/filesystem.h>
#include <io/util.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>

#ifdef _WIN32
#include <Windows.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif
#endif

#ifdef __SWITCH__
#include <sys/stat.h>

SharedFilePtr open_shared_file(const fs::path &path, int flags) {
    // One writable host stream permits later guest writers without reopening a live reader.
    const auto host_path = path.generic_string();
    FILE *file = fopen(host_path.c_str(), "rb+");
    const bool writable = file != nullptr;
    if (!file && !(flags & SCE_O_WRONLY))
        file = fopen(host_path.c_str(), "rb");
    if (!file)
        return {};
    // Keep read-ahead across positional reads; newlib discards it on seeks in rb+ mode.
    setvbuf(file, nullptr, _IONBF, 0);
    return std::make_shared<SharedFile>(FilePtr(file, std::fclose), writable);
}

static int64_t read_host_file(SharedFile &shared, void *data, size_t size, int64_t offset) {
    FILE *file = shared.stream.get();
    clearerr(file);
    int64_t result = -1;
    if (ftello(file) == offset || fseeko(file, offset, SEEK_SET) == 0) {
        const auto bytes = fread(data, 1, size, file);
        result = bytes == 0 && ferror(file) ? -1 : static_cast<int64_t>(bytes);
    }
    // Horizon fails a read at or past the end of the file, where the Vita reads nothing (NFS Most
    // Wanted's streamer reads past the end of its dialogue files).
    if (result < 0) {
        struct stat info{};
        if (fstat(fileno(file), &info) == 0 && offset >= info.st_size) {
            clearerr(file);
            result = 0;
        }
    }
    return result;
}

SharedFile::ReadCacheEntry *SharedFile::prepare_read_cache(size_t size) {
    auto *entry = &read_cache.front();
    for (auto &candidate : read_cache) {
        if (candidate.size == 0 && candidate.capacity == size)
            return &candidate;
        if (candidate.last_use < entry->last_use)
            entry = &candidate;
    }
    entry->size = 0;
    if (entry->capacity == size)
        return entry;

    read_cache_allocated -= entry->capacity;
    entry->data.reset();
    entry->capacity = 0;
    while (read_cache_allocated + size > read_cache_capacity) {
        ReadCacheEntry *victim = nullptr;
        for (auto &candidate : read_cache) {
            if (&candidate != entry && candidate.capacity && (!victim || candidate.last_use < victim->last_use))
                victim = &candidate;
        }
        read_cache_allocated -= victim->capacity;
        victim->data.reset();
        victim->size = victim->capacity = 0;
        victim->last_use = 0;
    }
    entry->data.reset(new (std::nothrow) uint8_t[size]);
    if (!entry->data)
        return nullptr;
    entry->capacity = size;
    read_cache_allocated += size;
    return entry;
}

void SharedFile::invalidate_read_cache() {
    for (auto &entry : read_cache)
        entry.size = 0;
    sequential_read_end = -1;
    sequential_read_bytes = 0;
}

int64_t SharedFile::read_at(void *data, size_t size, int64_t offset) {
    if (offset < 0 || size > static_cast<uint64_t>(std::numeric_limits<int64_t>::max() - offset)) {
        errno = EINVAL;
        return -1;
    }
    if (size == 0)
        return 0;
    if (offset != sequential_read_end)
        sequential_read_bytes = 0;

    auto finish = [&](int64_t bytes) {
        if (bytes > 0) {
            sequential_read_end = offset + bytes;
            sequential_read_bytes = std::min<uint64_t>(read_cache_capacity, sequential_read_bytes + bytes);
        }
        return bytes;
    };
    auto *output = static_cast<uint8_t *>(data);
    size_t copied = 0;
    while (copied < size) {
        const int64_t position = offset + static_cast<int64_t>(copied);
        ReadCacheEntry *entry = nullptr;
        for (auto &candidate : read_cache) {
            if (position >= candidate.offset && static_cast<uint64_t>(position - candidate.offset) < candidate.size) {
                entry = &candidate;
                break;
            }
        }
        bool short_read = false;
        if (!entry) {
            const auto remaining = size - copied;
            if (remaining >= 64 * 1024) {
                const auto bytes = read_host_file(*this, output + copied, remaining, position);
                return finish(bytes < 0 ? (copied ? static_cast<int64_t>(copied) : -1) : static_cast<int64_t>(copied) + bytes);
            }

            size_t read_ahead = read_cache_block_size;
            while (read_ahead < read_cache_capacity && read_ahead <= sequential_read_bytes + copied)
                read_ahead *= 2;
            const auto prefix = static_cast<size_t>(position % read_cache_block_size);
            const auto needed = (prefix + remaining + read_cache_block_size - 1) / read_cache_block_size * read_cache_block_size;
            const auto fill_size = std::max(read_ahead, needed);
            entry = prepare_read_cache(fill_size);
            if (!entry) {
                const auto bytes = read_host_file(*this, output + copied, remaining, position);
                return finish(bytes < 0 ? (copied ? static_cast<int64_t>(copied) : -1) : static_cast<int64_t>(copied) + bytes);
            }

            entry->offset = position - prefix;
            const size_t available = std::min<uint64_t>(fill_size, std::numeric_limits<int64_t>::max() - entry->offset);
            const auto bytes = read_host_file(*this, entry->data.get(), available, entry->offset);
            entry->size = bytes > 0 ? static_cast<size_t>(bytes) : 0;
            if (bytes < 0)
                return finish(copied ? static_cast<int64_t>(copied) : -1);
            if (prefix >= entry->size)
                break;
            short_read = entry->size < available;
        }

        entry->last_use = ++read_cache_clock;
        const auto index = static_cast<size_t>(position - entry->offset);
        const auto bytes = std::min(size - copied, entry->size - index);
        std::memcpy(output + copied, entry->data.get() + index, bytes);
        copied += bytes;
        if (short_read)
            break;
    }
    return finish(copied);
}
#endif

#ifdef _WIN32
// To open wide files for Boost.Filesystem, we also need the appropriate wide mode flags for Windows, and normal flags for other OS
const wchar_t *translate_open_mode(const int flags) {
    // An APPEND write goes to the end of the file in write_file, so no host mode appends
    if (flags & SCE_O_WRONLY)
        return L"rb+";
    return L"rb";
}
#else
const char *translate_open_mode(const int flags) {
    // An APPEND write goes to the end of the file in write_file, so no host mode appends
    if (flags & SCE_O_WRONLY)
        return "rb+";
    return "rb";
}
#endif

int create_new_file(const fs::path &path) {
#ifdef _WIN32
    FILE *const file = _wfopen(path.generic_wstring().c_str(), L"wbx");
#else
    FILE *const file = std::fopen(path.generic_string().c_str(), "wbx");
#endif
    if (!file)
        return errno;
    std::fclose(file);
    return 0;
}

std::error_code rename_no_replace(const fs::path &from, const fs::path &to) {
#ifdef _WIN32
    if (MoveFileExW(from.generic_wstring().c_str(), to.generic_wstring().c_str(), 0))
        return {};
    return std::error_code(static_cast<int>(GetLastError()), std::system_category());
#elif defined(__APPLE__)
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0)
        return {};
    return std::error_code(errno, std::generic_category());
#elif defined(__linux__)
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
        return {};
    if (errno != ENOSYS && errno != EINVAL)
        return std::error_code(errno, std::generic_category());
    // A kernel or filesystem without the flag gets the check and the rename as two steps
    std::error_code error;
    if (fs::exists(to, error))
        return std::make_error_code(std::errc::file_exists);
    if (error)
        return error;
    fs::rename(from, to, error);
    return error;
#else
    std::error_code error;
    if (fs::exists(to, error))
        return std::make_error_code(std::errc::file_exists);
    if (error)
        return error;
    fs::rename(from, to, error);
    return error;
#endif
}
