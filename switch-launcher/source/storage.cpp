// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later
// Derived in part from Dolphin-NX and Cemu-NX storage code.

#include "storage.h"

#include <switch.h>
#ifdef __SWITCH2__
// No USB host on the Switch 2: kaiHEN never answers usb:hs.
#include "usbhsfs_switch2_stub.h"
#else
#include <usbhsfs.h>
#endif

// libsmb2.h uses constants and types declared by smb2.h.
// clang-format off
#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
// clang-format on

#include <sys/iosupport.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Vita3KLauncher::Storage {
namespace {

constexpr std::size_t SMB_READ_AHEAD_MIN_BYTES = 64 * 1024;
constexpr std::size_t SMB_READ_AHEAD_MAX_BYTES = 1024 * 1024;
constexpr std::size_t SMB_READ_AHEAD_BUDGET = 16 * 1024 * 1024;
constexpr auto SMB_DIRECTORY_CACHE_LIFETIME = std::chrono::seconds(3);
constexpr std::size_t SMB_DIRECTORY_CACHE_LIMIT = 32;
constexpr std::size_t SMB_DIRECTORY_ENTRY_LIMIT = 4096;
constexpr std::uint64_t MAX_FILE_POSITION = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());

static_assert(std::numeric_limits<off_t>::is_signed,
    "The SMB devoptab requires a signed off_t");

struct SmbMount;
struct SmbDevice;

struct CachedDirectoryEntry {
    std::string name;
    struct stat info{};
};

struct CachedDirectory {
    std::vector<CachedDirectoryEntry> entries;
    std::chrono::steady_clock::time_point expires;
    bool complete = false;
};

struct SmbFile {
    // devoptab supplies raw unconstructed storage. Keep the shared owner in a
    // separately constructed object so an open descriptor pins its mount even
    // after the registration has been tombstoned.
    std::shared_ptr<SmbMount> *lifetime = nullptr;
    SmbMount *mount = nullptr;
    smb2fh *handle = nullptr;
    std::uint8_t *read_ahead = nullptr;
    std::size_t read_ahead_capacity = 0;
    std::size_t read_ahead_offset = 0;
    std::size_t read_ahead_size = 0;
    std::size_t read_ahead_window = SMB_READ_AHEAD_MIN_BYTES;
    std::uint64_t position = 0;
    bool append = false;
};

struct SmbDir {
    std::shared_ptr<SmbMount> *lifetime = nullptr;
    SmbMount *mount = nullptr;
    smb2dir *handle = nullptr;
    std::vector<CachedDirectoryEntry> *entries = nullptr;
    std::size_t entry_index = 0;
    bool from_cache = false;
    bool complete = false;
    // More entries than SMB_DIRECTORY_ENTRY_LIMIT: the listing is not cached as complete
    bool truncated = false;
    char path[PATH_MAX]{};
};

// libsmb2 keeps every context in one unguarded list (active_contexts in its init.c), and contexts
// are made on worker threads and destroyed wherever their last owner lets go.
std::mutex s_smb_context_mutex;

struct SmbMount {
    SmbShare config;
    SmbDevice *device = nullptr;
    smb2_context *context = nullptr;
    bool connected = false;
    std::atomic_bool retired{false};
    // The connection dropped (the console slept, the server restarted): nothing more is sent on it
    std::atomic_bool lost{false};
    std::atomic<SmbConnectionState> state{ SmbConnectionState::Disconnected };
    std::string last_error;
    std::mutex io_mutex;
    std::size_t read_ahead_bytes = 0;
    std::unordered_map<std::string, CachedDirectory> directory_cache;

    ~SmbMount() {
        if (!context)
            return;
        if (connected && !lost.load(std::memory_order_acquire))
            smb2_disconnect_share(context);
        std::lock_guard lock(s_smb_context_mutex);
        smb2_destroy_context(context);
    }
};

// Newlib may have dispatched a callback using deviceData before RemoveDevice
// returns. Keep every registration record at a stable address for the process
// lifetime and tombstone its shared owner on unmount; a remount receives a new
// record, so an old callback can never acquire the replacement connection.
struct SmbDevice {
    std::string device_name;
    std::string root_path;
    devoptab_t devoptab{};
    std::shared_ptr<SmbMount> mount;
};

std::mutex s_mount_mutex;
std::vector<std::shared_ptr<SmbMount>> s_smb_mounts;
std::vector<std::unique_ptr<SmbDevice>> s_smb_devices;
// Unmounted, their connection still to close: closing one can wait on the network, so the keeper
// thread does it rather than the UI thread that unmounted them
std::vector<std::shared_ptr<SmbMount>> s_smb_closing;
// The keeper thread (KeeperLoop)
std::mutex s_keeper_mutex;
std::condition_variable s_keeper_wake;
std::thread s_keeper;
std::atomic_bool s_keeper_stop{false};
bool s_keeper_kick = false;
struct SmbStatusRecord {
    SmbConnectionState state = SmbConnectionState::Disconnected;
    std::string error;
};
std::unordered_map<std::string, SmbStatusRecord> s_smb_status;
bool s_usb_initialized = false;
bool s_shutdown_requested = false;
std::atomic<std::uint64_t> s_usb_generation{ 0 };
std::mutex s_usb_mutex;
std::vector<UsbHsFsDevice> s_usb_devices;
std::mutex s_usb_callback_mutex;
UsbStatusCallback s_usb_callback = nullptr;
void *s_usb_callback_data = nullptr;

void ClearError(std::string *error) {
    if (error)
        error->clear();
}

void SetSmbStatus(const std::string &id, SmbConnectionState state,
                  const std::string &error = {}) {
    std::lock_guard lock(s_mount_mutex);
    s_smb_status[id] = {state, error};
}

void SetErrno(_reent *reent, int error) {
    if (reent)
        reent->_errno = error;
}

int Fail(_reent *reent, int error) {
    SetErrno(reent, error > 0 ? error : EIO);
    return -1;
}

void Succeed(_reent *reent) {
    SetErrno(reent, 0);
}

// With the I/O mutex held: whether a request can be sent on the connection. Clears the last server
// status, so that SmbError() sees this request's only.
bool SmbBegin(SmbMount &mount) {
    if (mount.lost.load(std::memory_order_acquire))
        return false;
    smb2_set_error(mount.context, "");
    return true;
}

void MarkSmbLost(SmbMount &mount) {
    mount.lost.store(true, std::memory_order_release);
    mount.state.store(SmbConnectionState::Failed, std::memory_order_release);
}

// With the I/O mutex held: the errno of a request that failed (result < 0, or 0 when it returned no
// handle), from the server's status when it sent one. A request that failed because the connection
// dropped marks the mount lost and gives ENOTCONN, at once from then on instead of a timeout each time.
int SmbError(SmbMount &mount, int result, int fallback = EIO) {
    const std::uint32_t status = static_cast<std::uint32_t>(smb2_get_nterror(mount.context));
    int error = result < 0 ? -result : fallback;
    if (status != 0) {
        const int mapped = nterror_to_errno(status);
        if (mapped > 0)
            error = mapped;
    }
    bool lost = error == ETIMEDOUT || error == ENETRESET || error == EPIPE || error == ECONNRESET
        || error == ECONNABORTED || error == ENOTCONN || status == SMB2_STATUS_USER_SESSION_DELETED;
    // No answer from the server: libsmb2 gives -1, or no handle, when the socket fails. An echo tells
    // that from a failure of the request itself.
    if (!lost && status == 0 && (result == -1 || result == 0))
        lost = smb2_echo(mount.context) < 0;
    if (lost) {
        MarkSmbLost(mount);
        return ENOTCONN;
    }
    return error;
}

bool AsciiIEquals(const std::string &a, const std::string &b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const char x, const char y) {
        const auto lower = [](const unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; };
        return lower(static_cast<unsigned char>(x)) == lower(static_cast<unsigned char>(y));
    });
}

bool ValidId(const std::string &id) {
    if (id.empty() || id.size() > 16)
        return false;
    return std::all_of(id.begin(), id.end(), [](const unsigned char character) {
        return (character >= 'a' && character <= 'z')
            || (character >= 'A' && character <= 'Z')
            || (character >= '0' && character <= '9')
            || character == '_';
    });
}

std::string DeviceNameForId(const std::string &id) {
    return ValidId(id) ? "v3ksmb_" + id : std::string{};
}

template <typename Destination, typename Source>
bool CheckedAssign(Destination &destination, const Source source) {
    static_assert(std::is_integral_v<Destination> && std::is_integral_v<Source>);

    if constexpr (std::is_signed_v<Source>) {
        if (source < 0) {
            if constexpr (!std::is_signed_v<Destination>) {
                return false;
            } else {
                if (static_cast<std::intmax_t>(source)
                    < static_cast<std::intmax_t>(std::numeric_limits<Destination>::min()))
                    return false;
            }
        } else if (static_cast<std::uintmax_t>(source)
            > static_cast<std::uintmax_t>(std::numeric_limits<Destination>::max())) {
            return false;
        }
    } else if (static_cast<std::uintmax_t>(source)
        > static_cast<std::uintmax_t>(std::numeric_limits<Destination>::max())) {
        return false;
    }

    destination = static_cast<Destination>(source);
    return true;
}

// Converts a devoptab path to the share-relative form expected by libsmb2 and
// verifies that a second path (notably rename's destination) cannot escape to a
// different registered device.
int NormalizePath(const SmbMount *mount, const char *source, char *destination,
    const std::size_t destination_size) {
    if (!mount || !mount->device || !source || !destination || destination_size == 0)
        return EFAULT;

    const char *colon = std::strchr(source, ':');
    if (!colon)
        return EINVAL;
    const std::size_t device_length = static_cast<std::size_t>(colon - source);
    if (device_length != mount->device->device_name.size()
        || std::memcmp(source, mount->device->device_name.data(), device_length) != 0) {
        return EXDEV;
    }

    const char *input = colon + 1;
    while (*input == '/' || *input == '\\')
        ++input;

    std::size_t length = 0;
    bool previous_was_slash = false;
    for (; *input; ++input) {
        const bool is_slash = *input == '/' || *input == '\\';
        if (is_slash && previous_was_slash)
            continue;
        previous_was_slash = is_slash;
        if (length + 1 >= destination_size)
            return ENAMETOOLONG;
        destination[length++] = is_slash ? '/' : *input;
    }
    while (length != 0 && destination[length - 1] == '/')
        --length;
    destination[length] = '\0';
    return 0;
}

int FillStat(struct stat *output, const smb2_stat_64 &input) {
    if (!output)
        return EFAULT;
    if (input.smb2_size > MAX_FILE_POSITION)
        return EOVERFLOW;

    std::memset(output, 0, sizeof(*output));
    switch (input.smb2_type) {
    case SMB2_TYPE_FILE:
        output->st_mode = S_IFREG | 0666;
        break;
    case SMB2_TYPE_DIRECTORY:
        output->st_mode = S_IFDIR | 0777;
        break;
    case SMB2_TYPE_LINK:
        output->st_mode = S_IFLNK | 0777;
        break;
    default:
        output->st_mode = S_IFREG | 0444;
        break;
    }

    // st_ino and st_nlink are advisory, and newlib types both as 16-bit here
    // while SMB reports a 64-bit file id. Fold and clamp them instead of
    // rejecting the entry, or every real share enumerates as empty.
    const std::uint64_t id = input.smb2_ino;
    output->st_ino = static_cast<ino_t>(id ^ (id >> 16) ^ (id >> 32) ^ (id >> 48));
    const std::uint64_t links = input.smb2_nlink ? input.smb2_nlink : 1;
    output->st_nlink = static_cast<nlink_t>(
        std::min<std::uint64_t>(links, std::numeric_limits<nlink_t>::max()));
    if (!CheckedAssign(output->st_size, input.smb2_size)
        || !CheckedAssign(output->st_atime, input.smb2_atime)
        || !CheckedAssign(output->st_mtime, input.smb2_mtime)
        || !CheckedAssign(output->st_ctime, input.smb2_ctime)
        || !CheckedAssign(output->st_blksize, 65536)) {
        std::memset(output, 0, sizeof(*output));
        return EOVERFLOW;
    }
    return 0;
}

std::shared_ptr<SmbMount> MountFrom(_reent *reent) {
    auto *device=reent?static_cast<SmbDevice *>(reent->deviceData):nullptr;
    if(!device)return {};
    std::lock_guard lock(s_mount_mutex);
    std::shared_ptr<SmbMount> mount=device->mount;
    if(!mount||mount->retired.load(std::memory_order_acquire))return {};
    return mount;
}

std::shared_ptr<SmbMount> MountFrom(const SmbFile *file) {
    return file&&file->lifetime?*file->lifetime:std::shared_ptr<SmbMount>{};
}

std::shared_ptr<SmbMount> MountFrom(const SmbDir *directory) {
    return directory&&directory->lifetime?*directory->lifetime:std::shared_ptr<SmbMount>{};
}

bool PinMount(SmbFile *file,std::shared_ptr<SmbMount> mount) {
    file->lifetime=new(std::nothrow)std::shared_ptr<SmbMount>(std::move(mount));
    if(!file->lifetime)return false;
    file->mount=file->lifetime->get();return true;
}

bool PinMount(SmbDir *directory,std::shared_ptr<SmbMount> mount) {
    directory->lifetime=new(std::nothrow)std::shared_ptr<SmbMount>(std::move(mount));
    if(!directory->lifetime)return false;
    directory->mount=directory->lifetime->get();return true;
}

void ReleaseMount(SmbFile *file) {
    auto *lifetime=file->lifetime;*file={};delete lifetime;
}

void ReleaseMount(SmbDir *directory) {
    auto *lifetime=directory->lifetime;*directory={};delete lifetime;
}

bool EnsureReadAhead(SmbFile *file, std::size_t capacity) {
    if (file->read_ahead_capacity >= capacity)
        return true;
    const std::size_t growth = capacity - file->read_ahead_capacity;
    if (file->mount->read_ahead_bytes > SMB_READ_AHEAD_BUDGET
        || growth > SMB_READ_AHEAD_BUDGET - file->mount->read_ahead_bytes) {
        return false;
    }
    void *memory = std::realloc(file->read_ahead, capacity);
    if (!memory)
        return false;
    file->read_ahead = static_cast<std::uint8_t *>(memory);
    file->mount->read_ahead_bytes += growth;
    file->read_ahead_capacity = capacity;
    return true;
}

void ReleaseReadAhead(SmbFile *file) {
    if (!file->read_ahead)
        return;
    std::free(file->read_ahead);
    file->read_ahead = nullptr;
    if (file->mount->read_ahead_bytes >= file->read_ahead_capacity)
        file->mount->read_ahead_bytes -= file->read_ahead_capacity;
    else
        file->mount->read_ahead_bytes = 0;
    file->read_ahead_capacity = 0;
    file->read_ahead_offset = 0;
    file->read_ahead_size = 0;
}

void DiscardReadAhead(SmbFile *file) {
    file->read_ahead_offset = 0;
    file->read_ahead_size = 0;
}

int SynchronizeFilePosition(SmbFile *file) {
    if (file->read_ahead_size == 0)
        return 0;
    if (file->position > static_cast<std::uint64_t>(INT64_MAX))
        return -EOVERFLOW;
    std::uint64_t position = 0;
    const std::int64_t result = smb2_lseek(file->mount->context, file->handle,
        static_cast<std::int64_t>(file->position), SEEK_SET, &position);
    if (result < 0)
        return static_cast<int>(result);
    if (position != file->position)
        return -EIO;
    DiscardReadAhead(file);
    return 0;
}

int PositionForAppend(SmbFile *file) {
    smb2_stat_64 info{};
    const int stat_result = smb2_fstat(file->mount->context, file->handle, &info);
    if (stat_result < 0)
        return stat_result;
    if (info.smb2_size > MAX_FILE_POSITION
        || info.smb2_size > static_cast<std::uint64_t>(INT64_MAX)) {
        return -EOVERFLOW;
    }

    std::uint64_t position = 0;
    const std::int64_t seek_result = smb2_lseek(file->mount->context, file->handle,
        static_cast<std::int64_t>(info.smb2_size), SEEK_SET, &position);
    if (seek_result < 0)
        return static_cast<int>(seek_result);
    if (position != info.smb2_size)
        return -EIO;
    file->position = position;
    DiscardReadAhead(file);
    return 0;
}

int AddFileOffset(const std::uint64_t base, const off_t displacement,
    std::uint64_t *result) {
    if (!result)
        return EFAULT;
    if (displacement >= 0) {
        const std::uint64_t positive = static_cast<std::uint64_t>(displacement);
        if (positive > MAX_FILE_POSITION - std::min(base, MAX_FILE_POSITION))
            return EOVERFLOW;
        *result = base + positive;
    } else {
        // -(OFF_MIN) is not representable, so form the magnitude without
        // negating the minimum signed value directly.
        const std::uint64_t magnitude = static_cast<std::uint64_t>(-(displacement + 1)) + 1;
        if (magnitude > base)
            return EINVAL;
        *result = base - magnitude;
    }
    if (*result > MAX_FILE_POSITION)
        return EOVERFLOW;
    return 0;
}

int SmbOpen(_reent *reent, void *state, const char *source, int flags, int) {
    auto *file = static_cast<SmbFile *>(state);
    if (!file)
        return Fail(reent, EFAULT);
    *file = {};

    std::shared_ptr<SmbMount> mount = MountFrom(reent);
    if (!mount)
        return Fail(reent, ENODEV);
    char path[PATH_MAX]{};
    const int path_error = NormalizePath(mount.get(), source, path, sizeof(path));
    if (path_error != 0)
        return Fail(reent, path_error);

    std::lock_guard lock(mount->io_mutex);
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    file->handle = smb2_open(mount->context, path, flags);
    if (!file->handle)
        return Fail(reent, SmbError(*mount, 0));
    // What is cached of its folder (even that it is not there) changes with it
    if (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC))
        mount->directory_cache.clear();
    if(!PinMount(file,mount)){
        smb2_close(mount->context,file->handle);*file={};return Fail(reent,ENOMEM);
    }
    file->append = (flags & O_APPEND) != 0;
    if (file->append) {
        const int result = PositionForAppend(file);
        if (result < 0) {
            const int error = SmbError(*mount, result);
            if (!mount->lost.load(std::memory_order_acquire))
                smb2_close(mount->context, file->handle);
            ReleaseMount(file);
            return Fail(reent, error);
        }
    }
    Succeed(reent);
    return 0;
}

int SmbClose(_reent *reent, void *state) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = MountFrom(file);
    if (!file || !mount || !file->handle)
        return Fail(reent, EBADF);

    int result = 0;
    {
        std::lock_guard lock(mount->io_mutex);
        ReleaseReadAhead(file);
        // On a lost connection the handle goes with the context
        if (SmbBegin(*mount)) {
            result = smb2_close(mount->context, file->handle);
            if (result == -1 && smb2_get_nterror(mount->context) == 0) {
                // The socket failed. smb2_close has freed what its queued request points at, so the
                // context is not used again, not even for an echo.
                MarkSmbLost(*mount);
                result = -ENOTCONN;
            } else if (result < 0) {
                result = -SmbError(*mount, result);
            }
        }
        ReleaseMount(file);
    }
    if (result < 0)
        return Fail(reent, -result);
    Succeed(reent);
    return 0;
}

ssize_t SmbRead(_reent *reent, void *state, char *output, std::size_t length) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = MountFrom(file);
    if (!file || !mount || !file->handle)
        return Fail(reent, EBADF);
    if (length > static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()))
        return Fail(reent, EOVERFLOW);
    if (length != 0 && !output)
        return Fail(reent, EFAULT);
    if (length == 0) {
        Succeed(reent);
        return 0;
    }

    std::lock_guard lock(mount->io_mutex);
    const std::uint32_t maximum = std::max<std::uint32_t>(1, smb2_get_max_read_size(mount->context));
    std::size_t total = 0;

    if (file->read_ahead_offset < file->read_ahead_size) {
        const std::uint64_t representable = MAX_FILE_POSITION - file->position;
        const std::size_t cached = std::min({ length,
            file->read_ahead_size - file->read_ahead_offset,
            static_cast<std::size_t>(std::min<std::uint64_t>(
                representable, std::numeric_limits<std::size_t>::max())) });
        if (cached != 0) {
            std::memcpy(output, file->read_ahead + file->read_ahead_offset, cached);
            file->read_ahead_offset += cached;
            file->position += cached;
            total += cached;
        }
        if (file->read_ahead_offset == file->read_ahead_size)
        {
            DiscardReadAhead(file);
            file->read_ahead_window = std::min(file->read_ahead_window * 2,
                SMB_READ_AHEAD_MAX_BYTES);
        }
    }

    while (total < length) {
        const std::uint64_t representable = MAX_FILE_POSITION - file->position;
        if (representable == 0) {
            if (total == 0)
                return Fail(reent, EOVERFLOW);
            break;
        }
        const std::size_t remaining = length - total;
        const std::size_t wanted = std::min(file->read_ahead_window,
            static_cast<std::size_t>(maximum));
        const bool use_read_ahead = remaining < wanted && EnsureReadAhead(file, wanted);
        const std::size_t desired = use_read_ahead ? wanted : remaining;
        const std::uint32_t amount = static_cast<std::uint32_t>(std::min({ desired, static_cast<std::size_t>(maximum),
            static_cast<std::size_t>(std::min<std::uint64_t>(
                representable, std::numeric_limits<std::size_t>::max())) }));
        if (amount == 0) {
            if (total == 0)
                return Fail(reent, EOVERFLOW);
            break;
        }

        std::uint8_t *destination = use_read_ahead ? file->read_ahead
                                                   : reinterpret_cast<std::uint8_t *>(output + total);
        int result = -ENOTCONN;
        if (SmbBegin(*mount)) {
            result = smb2_read(mount->context, file->handle, destination, amount);
            if (result < 0)
                result = -SmbError(*mount, result);
        }
        if (result < 0) {
            if (total == 0)
                return Fail(reent, -result);
            Succeed(reent);
            return static_cast<ssize_t>(total);
        }
        if (result == 0)
            break;
        if (result > static_cast<int>(amount)) {
            if (total == 0)
                return Fail(reent, EIO);
            break;
        }

        const std::size_t bytes_read = static_cast<std::size_t>(result);
        if (use_read_ahead) {
            file->read_ahead_offset = 0;
            file->read_ahead_size = bytes_read;
            const std::size_t copied = std::min(remaining, bytes_read);
            std::memcpy(output + total, file->read_ahead, copied);
            file->read_ahead_offset = copied;
            file->position += copied;
            total += copied;
            if (file->read_ahead_offset == file->read_ahead_size)
            {
                DiscardReadAhead(file);
                file->read_ahead_window = std::min(file->read_ahead_window * 2,
                    SMB_READ_AHEAD_MAX_BYTES);
            }
            break;
        }

        file->position += bytes_read;
        total += bytes_read;
        if (bytes_read < amount)
            break;
    }

    Succeed(reent);
    return static_cast<ssize_t>(total);
}

ssize_t SmbWrite(_reent *reent, void *state, const char *input, std::size_t length) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = MountFrom(file);
    if (!file || !mount || !file->handle)
        return Fail(reent, EBADF);
    if (length > static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()))
        return Fail(reent, EOVERFLOW);
    if (length != 0 && !input)
        return Fail(reent, EFAULT);
    if (length == 0) {
        Succeed(reent);
        return 0;
    }

    std::lock_guard lock(mount->io_mutex);
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    const int positioned = file->append ? PositionForAppend(file)
                                        : SynchronizeFilePosition(file);
    if (positioned < 0)
        return Fail(reent, SmbError(*mount, positioned));

    const std::uint32_t maximum = std::max<std::uint32_t>(1, smb2_get_max_write_size(mount->context));
    std::size_t total = 0;
    while (total < length) {
        const std::uint64_t representable = MAX_FILE_POSITION - file->position;
        if (representable == 0) {
            if (total == 0)
                return Fail(reent, EFBIG);
            break;
        }
        const std::uint32_t amount = static_cast<std::uint32_t>(std::min({ length - total, static_cast<std::size_t>(maximum),
            static_cast<std::size_t>(std::min<std::uint64_t>(
                representable, std::numeric_limits<std::size_t>::max())) }));
        if (amount == 0) {
            if (total == 0)
                return Fail(reent, EFBIG);
            break;
        }
        int result = -ENOTCONN;
        if (SmbBegin(*mount)) {
            result = smb2_write(mount->context, file->handle,
                reinterpret_cast<const std::uint8_t *>(input + total), amount);
            if (result < 0)
                result = -SmbError(*mount, result);
        }
        if (result < 0) {
            if (total == 0)
                return Fail(reent, -result);
            Succeed(reent);
            return static_cast<ssize_t>(total);
        }
        // The cached size (or absence) of the file is out of date
        mount->directory_cache.clear();
        if (result == 0 || result > static_cast<int>(amount)) {
            if (total == 0)
                return Fail(reent, EIO);
            break;
        }
        const std::size_t bytes_written = static_cast<std::size_t>(result);
        total += bytes_written;
        file->position += bytes_written;
    }

    Succeed(reent);
    return static_cast<ssize_t>(total);
}

off_t SmbSeek(_reent *reent, void *state, off_t displacement, int origin) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = MountFrom(file);
    if (!file || !mount || !file->handle) {
        Fail(reent, EBADF);
        return static_cast<off_t>(-1);
    }
    if (origin != SEEK_SET && origin != SEEK_CUR && origin != SEEK_END) {
        Fail(reent, EINVAL);
        return static_cast<off_t>(-1);
    }

    std::lock_guard lock(mount->io_mutex);
    std::uint64_t base = 0;
    if (origin == SEEK_CUR) {
        base = file->position;
    } else if (origin == SEEK_END) {
        smb2_stat_64 info{};
        if (!SmbBegin(*mount)) {
            Fail(reent, ENOTCONN);
            return static_cast<off_t>(-1);
        }
        const int result = smb2_fstat(mount->context, file->handle, &info);
        if (result < 0) {
            Fail(reent, SmbError(*mount, result));
            return static_cast<off_t>(-1);
        }
        if (info.smb2_size > MAX_FILE_POSITION) {
            Fail(reent, EOVERFLOW);
            return static_cast<off_t>(-1);
        }
        base = info.smb2_size;
    }

    std::uint64_t target = 0;
    const int offset_error = AddFileOffset(base, displacement, &target);
    if (offset_error != 0) {
        Fail(reent, offset_error);
        return static_cast<off_t>(-1);
    }

    if (file->read_ahead_size != 0
        && file->read_ahead_offset <= file->position) {
        const std::uint64_t cache_start = file->position - file->read_ahead_offset;
        const std::uint64_t cache_end = cache_start + file->read_ahead_size;
        if (cache_end >= cache_start && target >= cache_start && target <= cache_end) {
            file->read_ahead_offset = static_cast<std::size_t>(target - cache_start);
            file->position = target;
            if (file->read_ahead_offset == file->read_ahead_size)
                DiscardReadAhead(file);
            Succeed(reent);
            return static_cast<off_t>(target);
        }
    }

    std::uint64_t result_position = 0;
    const std::int64_t result = smb2_lseek(mount->context, file->handle,
        static_cast<std::int64_t>(target), SEEK_SET, &result_position);
    if (result < 0) {
        Fail(reent, static_cast<int>(-result));
        return static_cast<off_t>(-1);
    }
    if (result_position != target || result_position > MAX_FILE_POSITION) {
        // The requested target was representable, so a different response is a
        // protocol/library inconsistency. Restore the logical cursor and drop
        // any stale read-ahead state before returning an error.
        std::uint64_t ignored = 0;
        smb2_lseek(mount->context, file->handle,
            static_cast<std::int64_t>(file->position), SEEK_SET, &ignored);
        DiscardReadAhead(file);
        file->read_ahead_window = SMB_READ_AHEAD_MIN_BYTES;
        Fail(reent, result_position > MAX_FILE_POSITION ? EOVERFLOW : EIO);
        return static_cast<off_t>(-1);
    }

    DiscardReadAhead(file);
    file->read_ahead_window = SMB_READ_AHEAD_MIN_BYTES;
    file->position = result_position;
    Succeed(reent);
    return static_cast<off_t>(result_position);
}

int SmbFstat(_reent *reent, void *state, struct stat *output) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = MountFrom(file);
    if (!file || !mount || !file->handle)
        return Fail(reent, EBADF);
    if (!output)
        return Fail(reent, EFAULT);

    std::lock_guard lock(mount->io_mutex);
    smb2_stat_64 info{};
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    const int result = smb2_fstat(mount->context, file->handle, &info);
    if (result < 0)
        return Fail(reent, SmbError(*mount, result));
    const int stat_error = FillStat(output, info);
    if (stat_error != 0)
        return Fail(reent, stat_error);
    Succeed(reent);
    return 0;
}

int SmbStat(_reent *reent, const char *source, struct stat *output) {
    std::shared_ptr<SmbMount> mount = MountFrom(reent);
    if (!mount)
        return Fail(reent, ENODEV);
    if (!output)
        return Fail(reent, EFAULT);
    char path[PATH_MAX]{};
    const int path_error = NormalizePath(mount.get(), source, path, sizeof(path));
    if (path_error != 0)
        return Fail(reent, path_error);

    if (path[0] == '\0') {
        std::memset(output, 0, sizeof(*output));
        output->st_mode = S_IFDIR | 0777;
        output->st_nlink = 1;
        Succeed(reent);
        return 0;
    }

    std::lock_guard lock(mount->io_mutex);
    // dirnext already receives complete SMB stat metadata. Publish it while a
    // directory is being enumerated so the launcher's immediate stat() for the
    // same entry remains a local lookup instead of one network request per row.
    const std::string full_path(path);
    const std::size_t slash = full_path.find_last_of('/');
    const std::string parent = slash == std::string::npos ? std::string{} : full_path.substr(0, slash);
    const std::string name = slash == std::string::npos ? full_path : full_path.substr(slash + 1);
    const auto cached_directory = mount->directory_cache.find(parent);
    if (cached_directory != mount->directory_cache.end() &&
        cached_directory->second.expires > std::chrono::steady_clock::now()) {
        // SMB names are not case-sensitive
        const auto cached_entry = std::find_if(cached_directory->second.entries.begin(),
            cached_directory->second.entries.end(), [&name](const CachedDirectoryEntry &entry) {
                return AsciiIEquals(entry.name, name);
            });
        if (cached_entry != cached_directory->second.entries.end()) {
            *output = cached_entry->info;
            Succeed(reent);
            return 0;
        }
        // The folder was listed whole just now: what is not in it is not there, without asking the
        // server (a scan asks for many files that are not there)
        if (cached_directory->second.complete && cached_directory->second.entries.size() < SMB_DIRECTORY_ENTRY_LIMIT)
            return Fail(reent, ENOENT);
    }
    smb2_stat_64 info{};
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    const int result = smb2_stat(mount->context, path, &info);
    if (result < 0)
        return Fail(reent, SmbError(*mount, result));
    const int stat_error = FillStat(output, info);
    if (stat_error != 0)
        return Fail(reent, stat_error);
    Succeed(reent);
    return 0;
}

template <typename Operation>
int PathOperation(_reent *reent, const char *source, Operation operation,
    const int root_error = EBUSY) {
    std::shared_ptr<SmbMount> mount = MountFrom(reent);
    if (!mount)
        return Fail(reent, ENODEV);
    char path[PATH_MAX]{};
    const int path_error = NormalizePath(mount.get(), source, path, sizeof(path));
    if (path_error != 0)
        return Fail(reent, path_error);
    if (path[0] == '\0')
        return Fail(reent, root_error);

    std::lock_guard lock(mount->io_mutex);
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    const int result = operation(mount.get(), path);
    if (result < 0)
        return Fail(reent, SmbError(*mount, result));
    mount->directory_cache.clear();
    Succeed(reent);
    return 0;
}

int SmbUnlink(_reent *reent, const char *path) {
    return PathOperation(reent, path, [](SmbMount *mount, const char *fixed) {
        return smb2_unlink(mount->context, fixed);
    });
}

int SmbMkdir(_reent *reent, const char *path, int) {
    return PathOperation(reent, path, [](SmbMount *mount, const char *fixed) { return smb2_mkdir(mount->context, fixed); }, EEXIST);
}

int SmbRmdir(_reent *reent, const char *path) {
    return PathOperation(reent, path, [](SmbMount *mount, const char *fixed) {
        return smb2_rmdir(mount->context, fixed);
    });
}

int SmbRename(_reent *reent, const char *source, const char *destination) {
    std::shared_ptr<SmbMount> mount = MountFrom(reent);
    if (!mount)
        return Fail(reent, ENODEV);
    char old_path[PATH_MAX]{};
    char new_path[PATH_MAX]{};
    const int old_error = NormalizePath(mount.get(), source, old_path, sizeof(old_path));
    if (old_error != 0)
        return Fail(reent, old_error);
    const int new_error = NormalizePath(mount.get(), destination, new_path, sizeof(new_path));
    if (new_error != 0)
        return Fail(reent, new_error);
    if (old_path[0] == '\0' || new_path[0] == '\0')
        return Fail(reent, EBUSY);

    std::lock_guard lock(mount->io_mutex);
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    const int result = smb2_rename(mount->context, old_path, new_path);
    if (result < 0)
        return Fail(reent, SmbError(*mount, result));
    mount->directory_cache.clear();
    Succeed(reent);
    return 0;
}

DIR_ITER *SmbDirOpen(_reent *reent, DIR_ITER *state, const char *source) {
    auto *directory = state ? static_cast<SmbDir *>(state->dirStruct) : nullptr;
    if (!directory) {
        Fail(reent, EFAULT);
        return nullptr;
    }
    *directory = {};

    std::shared_ptr<SmbMount> mount = MountFrom(reent);
    if (!mount) {
        Fail(reent, ENODEV);
        return nullptr;
    }
    char path[PATH_MAX]{};
    const int path_error = NormalizePath(mount.get(), source, path, sizeof(path));
    if (path_error != 0) {
        Fail(reent, path_error);
        return nullptr;
    }

    std::lock_guard lock(mount->io_mutex);
    const auto cached = mount->directory_cache.find(path);
    if (cached != mount->directory_cache.end() && cached->second.complete &&
        cached->second.expires > std::chrono::steady_clock::now()) {
        directory->entries = new (std::nothrow) std::vector<CachedDirectoryEntry>(cached->second.entries);
        if (!directory->entries) { Fail(reent, ENOMEM); return nullptr; }
        if(!PinMount(directory,mount)){delete directory->entries;*directory={};Fail(reent,ENOMEM);return nullptr;}
        directory->from_cache = true; directory->complete = true;
        std::snprintf(directory->path, sizeof(directory->path), "%s", path);
        Succeed(reent); return state;
    }
    if (cached != mount->directory_cache.end()) mount->directory_cache.erase(cached);
    if (!SmbBegin(*mount)) {
        Fail(reent, ENOTCONN);
        return nullptr;
    }
    directory->handle = smb2_opendir(mount->context, path);
    if (!directory->handle) {
        if (smb2_get_nterror(mount->context) == 0) {
            // The socket failed. smb2_opendir has freed what its queued request
            // points at, so the context is not used again, not even for an echo.
            MarkSmbLost(*mount);
            Fail(reent, ENOTCONN);
        } else {
            Fail(reent, SmbError(*mount, 0));
        }
        return nullptr;
    }
    directory->entries = new (std::nothrow) std::vector<CachedDirectoryEntry>();
    if (!directory->entries) { smb2_closedir(mount->context, directory->handle); *directory={}; Fail(reent,ENOMEM); return nullptr; }
    if(!PinMount(directory,mount)){
        smb2_closedir(mount->context,directory->handle);delete directory->entries;*directory={};
        Fail(reent,ENOMEM);return nullptr;
    }
    std::snprintf(directory->path, sizeof(directory->path), "%s", path);
    if(mount->directory_cache.size()>=SMB_DIRECTORY_CACHE_LIMIT)
        mount->directory_cache.erase(mount->directory_cache.begin());
    mount->directory_cache[path]={{},std::chrono::steady_clock::now()+SMB_DIRECTORY_CACHE_LIFETIME,false};
    Succeed(reent);
    return state;
}

int SmbDirReset(_reent *reent, DIR_ITER *state) {
    auto *directory = state ? static_cast<SmbDir *>(state->dirStruct) : nullptr;
    std::shared_ptr<SmbMount> mount = MountFrom(directory);
    if (!directory || !mount || (!directory->handle && !directory->from_cache))
        return Fail(reent, EBADF);
    std::lock_guard lock(mount->io_mutex);
    directory->entry_index=0;
    if(directory->from_cache){Succeed(reent);return 0;}
    smb2_rewinddir(mount->context, directory->handle);
    if(directory->entries)directory->entries->clear();
    directory->complete=false;
    directory->truncated=false;
    Succeed(reent);
    return 0;
}

int SmbDirNext(_reent *reent, DIR_ITER *state, char *name, struct stat *output) {
    auto *directory = state ? static_cast<SmbDir *>(state->dirStruct) : nullptr;
    std::shared_ptr<SmbMount> mount = MountFrom(directory);
    if (!directory || !mount || (!directory->handle && !directory->from_cache))
        return Fail(reent, EBADF);
    if (!name || !output)
        return Fail(reent, EFAULT);

    std::lock_guard lock(mount->io_mutex);
    if(directory->from_cache){
        if(!directory->entries||directory->entry_index>=directory->entries->size())return Fail(reent,ENOENT);
        const CachedDirectoryEntry &entry=(*directory->entries)[directory->entry_index++];
        if(entry.name.size()>NAME_MAX)return Fail(reent,ENAMETOOLONG);
        std::memcpy(name,entry.name.c_str(),entry.name.size()+1);*output=entry.info;Succeed(reent);return 0;
    }
    // An entry this devoptab cannot represent is skipped, not reported as the
    // end of the directory: failing here hides every remaining entry.
    for (;;) {
        const smb2dirent *entry = smb2_readdir(mount->context, directory->handle);
        if (!entry) {
            directory->complete=true;
            if(directory->truncated){
                // Only the first SMB_DIRECTORY_ENTRY_LIMIT entries were kept: listed again from the
                // server next time, not from the cache as if they were all of them
                mount->directory_cache.erase(directory->path);
            }else if(directory->entries){
                if(mount->directory_cache.size()>=SMB_DIRECTORY_CACHE_LIMIT)mount->directory_cache.erase(mount->directory_cache.begin());
                mount->directory_cache[directory->path]={*directory->entries,std::chrono::steady_clock::now()+SMB_DIRECTORY_CACHE_LIFETIME,true};
            }
            return Fail(reent, ENOENT);
        }
        if (!entry->name || std::strlen(entry->name) > NAME_MAX)
            continue;
        if (FillStat(output, entry->st) != 0)
            continue;
        std::memcpy(name, entry->name, std::strlen(entry->name) + 1);
        if(directory->entries&&directory->entries->size()<SMB_DIRECTORY_ENTRY_LIMIT){
            const CachedDirectoryEntry cached_entry{entry->name,*output};
            directory->entries->push_back(cached_entry);
            auto &incremental=mount->directory_cache[directory->path];
            if(incremental.entries.size()<SMB_DIRECTORY_ENTRY_LIMIT)
                incremental.entries.push_back(cached_entry);
            incremental.expires=std::chrono::steady_clock::now()+SMB_DIRECTORY_CACHE_LIFETIME;
            incremental.complete=false;
        }else if(directory->entries){
            directory->truncated=true;
        }
        Succeed(reent);
        return 0;
    }
}

int SmbDirClose(_reent *reent, DIR_ITER *state) {
    auto *directory = state ? static_cast<SmbDir *>(state->dirStruct) : nullptr;
    std::shared_ptr<SmbMount> mount = MountFrom(directory);
    if (!directory || !mount || (!directory->handle && !directory->from_cache))
        return Fail(reent, EBADF);

    {
        std::lock_guard lock(mount->io_mutex);
        if(directory->handle)smb2_closedir(mount->context, directory->handle);
        delete directory->entries;directory->entries=nullptr;
        ReleaseMount(directory);
    }
    Succeed(reent);
    return 0;
}

int SmbStatvfs(_reent *reent, const char *source, struct statvfs *output) {
    std::shared_ptr<SmbMount> mount = MountFrom(reent);
    if (!mount)
        return Fail(reent, ENODEV);
    if (!output)
        return Fail(reent, EFAULT);
    char path[PATH_MAX]{};
    const int path_error = NormalizePath(mount.get(), source, path, sizeof(path));
    if (path_error != 0)
        return Fail(reent, path_error);

    std::lock_guard lock(mount->io_mutex);
    struct smb2_statvfs info{};
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    const int result = smb2_statvfs(mount->context, path, &info);
    if (result < 0)
        return Fail(reent, SmbError(*mount, result));
    std::memset(output, 0, sizeof(*output));
    if (!CheckedAssign(output->f_bsize, info.f_bsize)
        || !CheckedAssign(output->f_frsize, info.f_frsize)
        || !CheckedAssign(output->f_blocks, info.f_blocks)
        || !CheckedAssign(output->f_bfree, info.f_bfree)
        || !CheckedAssign(output->f_bavail, info.f_bavail)
        || !CheckedAssign(output->f_files, info.f_files)
        || !CheckedAssign(output->f_ffree, info.f_ffree)
        || !CheckedAssign(output->f_favail, info.f_favail)
        || !CheckedAssign(output->f_fsid, info.f_fsid)
        || !CheckedAssign(output->f_flag, info.f_flag)
        || !CheckedAssign(output->f_namemax, info.f_namemax)) {
        std::memset(output, 0, sizeof(*output));
        return Fail(reent, EOVERFLOW);
    }
    Succeed(reent);
    return 0;
}

int SmbTruncate(_reent *reent, void *state, off_t length) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = MountFrom(file);
    if (!file || !mount || !file->handle)
        return Fail(reent, EBADF);
    if (length < 0)
        return Fail(reent, EINVAL);

    std::lock_guard lock(mount->io_mutex);
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    const int synchronized = SynchronizeFilePosition(file);
    if (synchronized < 0)
        return Fail(reent, SmbError(*mount, synchronized));
    const int result = smb2_ftruncate(
        mount->context, file->handle, static_cast<std::uint64_t>(length));
    if (result < 0)
        return Fail(reent, SmbError(*mount, result));
    mount->directory_cache.clear();
    Succeed(reent);
    return 0;
}

int SmbSync(_reent *reent, void *state) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = MountFrom(file);
    if (!file || !mount || !file->handle)
        return Fail(reent, EBADF);
    std::lock_guard lock(mount->io_mutex);
    if (!SmbBegin(*mount))
        return Fail(reent, ENOTCONN);
    const int result = smb2_fsync(mount->context, file->handle);
    if (result < 0)
        return Fail(reent, SmbError(*mount, result));
    Succeed(reent);
    return 0;
}

void UsbStatusChanged(const UsbHsFsDevice *devices, u32 count, void *) {
    {
        std::lock_guard lock(s_usb_mutex);
        s_usb_devices.clear();
        if (devices && count)
            s_usb_devices.assign(devices, devices + count);
        s_usb_generation.fetch_add(1, std::memory_order_release);
    }
    std::lock_guard callback_lock(s_usb_callback_mutex);
    if (s_usb_callback)
        s_usb_callback(s_usb_callback_data);
}

void PopulateDevoptab(SmbDevice *device) {
    device->devoptab.name = device->device_name.c_str();
    device->devoptab.structSize = sizeof(SmbFile);
    device->devoptab.open_r = SmbOpen;
    device->devoptab.close_r = SmbClose;
    device->devoptab.write_r = SmbWrite;
    device->devoptab.read_r = SmbRead;
    device->devoptab.seek_r = SmbSeek;
    device->devoptab.fstat_r = SmbFstat;
    device->devoptab.stat_r = SmbStat;
    device->devoptab.unlink_r = SmbUnlink;
    device->devoptab.rename_r = SmbRename;
    device->devoptab.mkdir_r = SmbMkdir;
    device->devoptab.dirStateSize = sizeof(SmbDir);
    device->devoptab.diropen_r = SmbDirOpen;
    device->devoptab.dirreset_r = SmbDirReset;
    device->devoptab.dirnext_r = SmbDirNext;
    device->devoptab.dirclose_r = SmbDirClose;
    device->devoptab.statvfs_r = SmbStatvfs;
    device->devoptab.ftruncate_r = SmbTruncate;
    device->devoptab.fsync_r = SmbSync;
    device->devoptab.deviceData = device;
    device->devoptab.rmdir_r = SmbRmdir;
    device->devoptab.lstat_r = SmbStat;
}

void HashBytes(std::uint64_t *hash, const void *data, std::size_t size) {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t index = 0; index < size; ++index) {
        *hash ^= bytes[index];
        *hash *= 1099511628211ULL;
    }
}

template <typename Value>
void HashInteger(std::uint64_t *hash, Value value) {
    for (std::size_t index = 0; index < sizeof(Value); ++index) {
        const std::uint8_t byte = static_cast<std::uint8_t>(value & 0xff);
        HashBytes(hash, &byte, 1);
        value >>= 8;
    }
}

template <std::size_t Size>
void HashText(std::uint64_t *hash, const char (&text)[Size]) {
    HashBytes(hash, text, strnlen(text, Size));
    const std::uint8_t separator = 0;
    HashBytes(hash, &separator, 1);
}

std::string FormatUsbId(const char *prefix, std::uint64_t hash) {
    char output[32];
    std::snprintf(output, sizeof(output), "%s-%016llx", prefix,
        static_cast<unsigned long long>(hash));
    return output;
}

std::string UsbPhysicalId(const UsbHsFsDevice &device) {
    std::uint64_t hash = 14695981039346656037ULL;
    HashInteger(&hash, device.vid); HashInteger(&hash, device.pid);
    HashText(&hash, device.serial_number);
    if (!device.serial_number[0]) {
        HashText(&hash, device.manufacturer); HashText(&hash, device.product_name);
        HashInteger(&hash, device.capacity);
    }
    return FormatUsbId("usbdev", hash);
}

std::string UsbVolumeId(const UsbHsFsDevice &device) {
    std::uint64_t hash = 14695981039346656037ULL;
    const std::string physical = UsbPhysicalId(device);
    HashBytes(&hash, physical.data(), physical.size());
    HashInteger(&hash, device.lun); HashInteger(&hash, device.fs_idx);
    HashInteger(&hash, device.fs_type); HashInteger(&hash, device.capacity);
    return FormatUsbId("usbvol", hash);
}

Location MakeUsbLocation(const UsbHsFsDevice &device) {
    Location location;
    location.id = UsbVolumeId(device); location.physical_id = UsbPhysicalId(device);
    location.mount_alias = device.name; location.path = device.name;
    if (!location.path.empty() && location.path.back() != '/') location.path += '/';
    location.serial_number.assign(device.serial_number,
        strnlen(device.serial_number, sizeof(device.serial_number)));
    location.vendor_id = device.vid; location.product_id = device.pid;
    location.lun = device.lun; location.partition = device.fs_idx;
    location.filesystem_type = device.fs_type; location.capacity = device.capacity;
    const std::uint64_t gib = device.capacity / (1024ULL * 1024ULL * 1024ULL);
    char label[256];
    std::snprintf(label, sizeof(label), "%s - %s%s%s (%llu GiB)", device.name,
        LIBUSBHSFS_FS_TYPE_STR(device.fs_type), device.product_name[0] ? " - " : "",
        device.product_name, static_cast<unsigned long long>(gib));
    location.label = label;
    return location;
}

struct SmbConnectResult {
    bool complete = false;
    int status = -ECONNABORTED;
};

void SmbConnectCallback(smb2_context *, int status, void *, void *private_data) {
    auto *result = static_cast<SmbConnectResult *>(private_data);
    result->status = status; result->complete = true;
}

// Connects a new context to the share: Connected, or Disconnected when cancelled and Failed otherwise,
// with the reason. The context of a connection that failed is destroyed here.
SmbConnectionState ConnectSmb(const SmbShare &share, std::shared_ptr<SmbMount> &connected_mount,
    std::string &error, const std::atomic_bool *cancel) {
    // Before the mount: destroying its context ends a pending connect, which writes here
    SmbConnectResult connection;
    auto mount = std::make_shared<SmbMount>();
    mount->config = share;
    {
        std::lock_guard lock(s_smb_context_mutex);
        mount->context = smb2_init_context();
    }
    if (!mount->context) {
        error = "Could not create the SMB client";
        return SmbConnectionState::Failed;
    }

    smb2_set_security_mode(mount->context, SMB2_NEGOTIATE_SIGNING_ENABLED);
    smb2_set_timeout(mount->context, 6);
    if (!share.user.empty())
        smb2_set_user(mount->context, share.user.c_str());
    if (!share.password.empty())
        smb2_set_password(mount->context, share.password.c_str());
    if (!share.domain.empty())
        smb2_set_domain(mount->context, share.domain.c_str());
    mount->state.store(SmbConnectionState::Connecting, std::memory_order_release);
    int connected = smb2_connect_share_async(mount->context, share.server.c_str(),
        share.share.c_str(), share.user.empty() ? nullptr : share.user.c_str(),
        SmbConnectCallback, &connection);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    auto last_address_change = std::chrono::steady_clock::now();
    while (connected >= 0 && !connection.complete) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            error = "SMB connection cancelled";
            return SmbConnectionState::Disconnected;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            error = "SMB connection timed out";
            return SmbConnectionState::Failed;
        }
        // While it connects, libsmb2 tries the addresses of the server's name together (happy
        // eyeballs): each has its own socket, and the next address is tried when libsmb2 is told
        // that the time it gave is up
        std::size_t socket_count = 0;
        int next_address_ms = -1;
        const t_socket *sockets = smb2_get_fds(mount->context, &socket_count, &next_address_ms);
        const short events = static_cast<short>(smb2_which_events(mount->context));
        std::array<pollfd, 8> descriptors{};
        const std::size_t count = std::min(socket_count, descriptors.size());
        for (std::size_t index = 0; index < count; ++index) {
            descriptors[index].fd = sockets[index];
            descriptors[index].events = events;
        }
        if (count == 0) {
            svcSleepThread(50'000'000LL);
            continue;
        }
        const int polled = ::poll(descriptors.data(), static_cast<nfds_t>(count), 100);
        if (polled < 0) {
            if (errno == EINTR)
                continue;
            connected = -errno;
            break;
        }
        if (polled == 0) {
            if (next_address_ms >= 0
                && std::chrono::steady_clock::now() - last_address_change >= std::chrono::milliseconds(next_address_ms)) {
                last_address_change = std::chrono::steady_clock::now();
                if (smb2_service_fd(mount->context, -1, 0) < 0) {
                    connected = -EIO;
                    break;
                }
            }
            continue;
        }
        for (std::size_t index = 0; index < count && !connection.complete; ++index) {
            if (descriptors[index].revents == 0)
                continue;
            if (smb2_service_fd(mount->context, descriptors[index].fd, descriptors[index].revents) < 0) {
                connected = -EIO;
                break;
            }
        }
    }
    if (connected >= 0)
        connected = connection.status;
    if (connected < 0) {
        const char *detail = smb2_get_error(mount->context);
        error = detail && *detail ? detail : "Could not connect to the SMB share";
        return SmbConnectionState::Failed;
    }
    mount->connected = true;
    mount->last_error.clear();
    mount->state.store(SmbConnectionState::Connected, std::memory_order_release);
    connected_mount = std::move(mount);
    return SmbConnectionState::Connected;
}

// Wakes whoever watches storage (the launcher's screen) when a connection changed by itself
void NotifyStorageChanged() {
    std::lock_guard lock(s_usb_callback_mutex);
    if (s_usb_callback)
        s_usb_callback(s_usb_callback_data);
}

// Says goodbye to the servers of unmounted shares and frees their connections. Each can wait on the
// network up to the timeout; a callback still running on one keeps it until it returns.
void CloseUnmountedSmb() {
    std::vector<std::shared_ptr<SmbMount>> closing;
    {
        std::lock_guard lock(s_mount_mutex);
        closing.swap(s_smb_closing);
    }
}

// Connects a share whose connection dropped again, and puts the new connection in place of the old
// one under the same name, so that its paths stay valid. Files still open on the old one keep
// failing, and it is closed once they are. False when it could not connect, or when the share was
// unmounted meanwhile (then a new mount is the user's).
bool ReplaceLostConnection(const std::shared_ptr<SmbMount> &old) {
    old->state.store(SmbConnectionState::Reconnecting, std::memory_order_release);
    std::shared_ptr<SmbMount> fresh;
    std::string error;
    const SmbConnectionState result = ConnectSmb(old->config, fresh, error, &s_keeper_stop);
    std::lock_guard lock(s_mount_mutex);
    const auto found = std::find(s_smb_mounts.begin(), s_smb_mounts.end(), old);
    if (found == s_smb_mounts.end() || old->retired.load(std::memory_order_acquire) || !old->device
        || s_shutdown_requested) {
        if (fresh)
            s_smb_closing.push_back(std::move(fresh));
        return false;
    }
    if (result != SmbConnectionState::Connected) {
        old->state.store(SmbConnectionState::Failed, std::memory_order_release);
        s_smb_status[old->config.id] = { SmbConnectionState::Failed, error };
        return false;
    }
    SmbDevice *device = old->device;
    fresh->device = device;
    old->retired.store(true, std::memory_order_release);
    device->mount = fresh;
    *found = fresh;
    s_smb_status[old->config.id] = { SmbConnectionState::Connected, {} };
    s_smb_closing.push_back(old);
    return true;
}

// Keeps the shares connected. A connection that dropped (found by a failed request, or by an echo to
// an idle share every 30 s) is made again at once, then after 5, 10, 20, 40 and 60 s; after that the
// share stays Failed until it is connected again by hand. Also closes the connections of unmounted
// shares.
void KeeperLoop() {
    struct Retry {
        std::weak_ptr<SmbMount> mount;
        int tries = 0;
        std::chrono::steady_clock::time_point next{};
    };
    static constexpr int DELAYS[] = { 5, 10, 20, 40, 60 };
    std::unordered_map<std::string, Retry> retries;
    auto next_ping = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        {
            std::unique_lock lock(s_keeper_mutex);
            s_keeper_wake.wait_for(lock, std::chrono::seconds(2), [] {
                return s_keeper_kick || s_keeper_stop.load(std::memory_order_acquire);
            });
            s_keeper_kick = false;
        }
        if (s_keeper_stop.load(std::memory_order_acquire))
            return;
        CloseUnmountedSmb();

        const auto now = std::chrono::steady_clock::now();
        const bool ping = now >= next_ping;
        if (ping)
            next_ping = now + std::chrono::seconds(30);
        std::vector<std::shared_ptr<SmbMount>> mounts;
        {
            std::lock_guard lock(s_mount_mutex);
            mounts = s_smb_mounts;
        }
        bool changed = false;
        for (const std::shared_ptr<SmbMount> &mount : mounts) {
            if (ping && !mount->lost.load(std::memory_order_acquire)) {
                // One that is being used finds out by itself
                std::unique_lock io_lock(mount->io_mutex, std::try_to_lock);
                if (io_lock.owns_lock() && SmbBegin(*mount) && smb2_echo(mount->context) < 0) {
                    MarkSmbLost(*mount);
                    changed = true;
                }
            }
            if (!mount->lost.load(std::memory_order_acquire) || mount->retired.load(std::memory_order_acquire))
                continue;
            Retry &retry = retries[mount->config.id];
            if (retry.mount.lock() != mount)
                retry = { mount, 0, now };
        }
        for (auto it = retries.begin(); it != retries.end();) {
            Retry &retry = it->second;
            const std::shared_ptr<SmbMount> mount = retry.mount.lock();
            // Connected again, unmounted or replaced meanwhile
            if (!mount || std::find(mounts.begin(), mounts.end(), mount) == mounts.end()
                || !mount->lost.load(std::memory_order_acquire)) {
                it = retries.erase(it);
                continue;
            }
            if (retry.tries > static_cast<int>(std::size(DELAYS)) || std::chrono::steady_clock::now() < retry.next) {
                ++it;
                continue;
            }
            if (s_keeper_stop.load(std::memory_order_acquire))
                return;
            changed = true;
            if (ReplaceLostConnection(mount)) {
                it = retries.erase(it);
                continue;
            }
            if (retry.tries < static_cast<int>(std::size(DELAYS)))
                retry.next = std::chrono::steady_clock::now() + std::chrono::seconds(DELAYS[retry.tries]);
            ++retry.tries;
            ++it;
        }
        mounts.clear();
        if (changed)
            NotifyStorageChanged();
    }
}

// Starts the keeper thread if it is not running. False when storage is shutting down.
bool EnsureKeeper() {
    std::lock_guard lock(s_keeper_mutex);
    if (s_keeper_stop.load(std::memory_order_acquire))
        return false;
    if (!s_keeper.joinable())
        s_keeper = std::thread(KeeperLoop);
    return true;
}

void KickKeeper() {
    {
        std::lock_guard lock(s_keeper_mutex);
        s_keeper_kick = true;
    }
    s_keeper_wake.notify_one();
}

} // namespace

Location SdLocation() {
    Location location;
    location.path = "sdmc:/";
    location.label = "SD Card";
    location.id = "sdmc";
    location.mount_alias = "sdmc:";
    return location;
}

std::vector<Location> ListLocalLocations() {
    std::vector<Location> result;
    result.emplace_back(SdLocation());
    std::vector<Location> usb = ListUsbLocations();
    result.insert(result.end(), std::make_move_iterator(usb.begin()),
        std::make_move_iterator(usb.end()));
    return result;
}

bool InitializeUsb(std::string *error) {
    ClearError(error);
    {
        std::lock_guard lock(s_mount_mutex);
        if (s_shutdown_requested) {
            if (error) *error = "Storage backend is shutting down";
            return false;
        }
        if (s_usb_initialized) return true;
        // Replay an unclean NTFS journal and list hidden game folders. FAT and
        // exFAT ignore both flags.
        usbHsFsSetFileSystemMountFlags(UsbHsFsMountFlags_ReplayJournal |
            UsbHsFsMountFlags_ShowHiddenFiles);
        const Result result = usbHsFsInitialize(0);
        if (R_FAILED(result)) {
            if (error) { char message[96]; std::snprintf(message, sizeof(message),
                "USB initialization failed (0x%08x)", result); *error = message; }
            return false;
        }
        s_usb_initialized = true;
        usbHsFsSetPopulateCallback(UsbStatusChanged, nullptr);
    }
    std::array<UsbHsFsDevice, 32> devices{};
    const u32 count = usbHsFsListMountedDevices(devices.data(), devices.size());
    UsbStatusChanged(devices.data(), count, nullptr);
    return true;
}

std::uint64_t UsbStatusGeneration() {
    return s_usb_generation.load(std::memory_order_acquire);
}

void SetUsbStatusCallback(UsbStatusCallback callback, void *user_data) {
    std::lock_guard lock(s_usb_callback_mutex);
    s_usb_callback = callback; s_usb_callback_data = callback ? user_data : nullptr;
}

UsbSnapshot GetUsbSnapshot() {
    UsbSnapshot snapshot;
    { std::lock_guard lock(s_mount_mutex); if (!s_usb_initialized) return snapshot; }
    std::lock_guard lock(s_usb_mutex);
    snapshot.generation = s_usb_generation.load(std::memory_order_acquire);
    snapshot.locations.reserve(s_usb_devices.size());
    for (const UsbHsFsDevice &device : s_usb_devices)
        if (device.name[0]) snapshot.locations.emplace_back(MakeUsbLocation(device));
    return snapshot;
}

std::vector<Location> ListUsbLocations() { return GetUsbSnapshot().locations; }

std::string ResolveUsbPath(const std::string &id) {
    const auto locations = ListUsbLocations();
    const auto found = std::find_if(locations.begin(), locations.end(),
        [&id](const Location &location) { return location.id == id; });
    return found == locations.end() ? std::string{} : found->path;
}

bool SafelyEjectUsb(const std::string &id, std::string *error) {
    ClearError(error);
    {
        std::lock_guard lock(s_mount_mutex);
        if (!s_usb_initialized) {
            if (error) *error = "USB storage is not initialized";
            return false;
        }
    }
    UsbHsFsDevice target{}; bool found = false;
    { std::lock_guard lock(s_usb_mutex); for (const UsbHsFsDevice &device : s_usb_devices)
        if (UsbVolumeId(device) == id || UsbPhysicalId(device) == id) {
            target = device; found = true; break;
        } }
    if (!found) { if (error) *error = "The USB drive is no longer connected"; return false; }
    // A file that is being closed can hold it for a moment
    bool unmounted = false;
    for (int attempt = 0; attempt < 4 && !unmounted; ++attempt) {
        if (attempt)
            svcSleepThread(50'000'000LL);
        unmounted = usbHsFsUnmountDevice(&target, true);
    }
    if (!unmounted) {
        if (error) *error = "Could not safely eject the USB drive; close files using it and try again";
        return false;
    }
    return true;
}

std::string SmbRootPath(const std::string &id) {
    const std::string device_name = DeviceNameForId(id);
    return device_name.empty() ? std::string{} : device_name + ":/";
}

std::string SmbBrowsePath(const SmbShare &share) {
    std::string result = SmbRootPath(share.id);
    if (result.empty() || share.path.empty())
        return result;

    std::string path = share.path;
    std::replace(path.begin(), path.end(), '\\', '/');
    while (!path.empty() && path.front() == '/')
        path.erase(path.begin());
    while (!path.empty() && path.back() == '/')
        path.pop_back();
    return path.empty() ? result : result + path;
}

bool MountSmb(const SmbShare &share, std::string *error, const std::atomic_bool *cancel) {
    ClearError(error);
    if (!ValidId(share.id) || share.server.empty() || share.share.empty()) {
        if (error)
            *error = "SMB share settings are incomplete";
        return false;
    }

    // A share whose connection dropped is mounted afresh
    bool lost = false;
    {
        std::lock_guard lock(s_mount_mutex);
        lost = std::any_of(s_smb_mounts.begin(), s_smb_mounts.end(),
            [&share](const std::shared_ptr<SmbMount> &mount) {
                return mount->config.id == share.id && mount->lost.load(std::memory_order_acquire);
            });
    }
    if (lost && !UnmountSmb(share.id, error))
        return false;

    {
        std::lock_guard lock(s_mount_mutex);
        if (s_shutdown_requested) {
            if (error)
                *error = "Storage backend is shutting down";
            s_smb_status[share.id] = {SmbConnectionState::Failed,
                "Storage backend is shutting down"};
            return false;
        }
        const auto exists = std::any_of(s_smb_mounts.begin(), s_smb_mounts.end(),
            [&share](const std::shared_ptr<SmbMount> &mount) {
                return mount->config.id == share.id;
            });
        if (exists) {
            s_smb_status[share.id]={SmbConnectionState::Connected,{}};
            return true;
        }
        s_smb_status[share.id] = {SmbConnectionState::Connecting, {}};
    }

    std::shared_ptr<SmbMount> mount;
    std::string failure;
    const SmbConnectionState connected = ConnectSmb(share, mount, failure, cancel);
    if (connected != SmbConnectionState::Connected) {
        if (error)
            *error = failure;
        SetSmbStatus(share.id, connected, failure);
        return false;
    }
    {
        std::lock_guard lock(s_mount_mutex);
        if (s_shutdown_requested) {
            if (error)
                *error = "Storage backend is shutting down";
            s_smb_status[share.id]={SmbConnectionState::Failed,"Storage backend is shutting down"};
            return false;
        }
        const auto duplicate = std::any_of(s_smb_mounts.begin(), s_smb_mounts.end(),
            [&share](const std::shared_ptr<SmbMount> &existing) {
                return existing->config.id == share.id;
            });
        if (duplicate) {
            // Mounted meanwhile: this connection closes on the keeper
            s_smb_closing.push_back(std::move(mount));
            s_smb_status[share.id]={SmbConnectionState::Connected,{}};
        } else {
            auto device=std::make_unique<SmbDevice>();
            device->device_name=DeviceNameForId(share.id);
            device->root_path=device->device_name+":/";
            device->mount=mount;
            PopulateDevoptab(device.get());
            mount->device=device.get();
            if (AddDevice(&device->devoptab) < 0) {
                mount->device=nullptr;
                if (error)
                    *error = "No free filesystem slot is available for the SMB share";
                s_smb_status[share.id]={SmbConnectionState::Failed,"No free filesystem slot is available for the SMB share"};
                s_smb_closing.push_back(std::move(mount));
                return false;
            }
            s_smb_devices.emplace_back(std::move(device));
            s_smb_mounts.emplace_back(std::move(mount));
            s_smb_status[share.id]={SmbConnectionState::Connected,{}};
        }
    }
    // Keeps it connected, and closes the connections left in s_smb_closing
    if (EnsureKeeper())
        KickKeeper();
    return true;
}

bool UnmountSmb(const std::string &id, std::string *error) {
    ClearError(error);
    std::shared_ptr<SmbMount> released;
    {
        std::lock_guard lock(s_mount_mutex);
        const auto iterator = std::find_if(s_smb_mounts.begin(), s_smb_mounts.end(),
            [&id](const std::shared_ptr<SmbMount> &mount) {
                return mount->config.id == id;
            });
        if (iterator == s_smb_mounts.end())
            return true;

        released = *iterator;
        released->retired.store(true,std::memory_order_release);
        SmbDevice *device=released->device;
        if (!device) {
            released->retired.store(false,std::memory_order_release);
            if (error)
                *error = "Could not unregister the SMB filesystem";
            return false;
        }
        // Tombstone the registration before RemoveDevice.  A callback already
        // dispatched by newlib can still hold deviceData, but once it reaches
        // MountFrom it can no longer acquire this (or a future) connection.
        std::shared_ptr<SmbMount> registered = std::move(device->mount);
        if (RemoveDevice(device->root_path.c_str()) < 0) {
            device->mount = std::move(registered);
            released->retired.store(false,std::memory_order_release);
            if (error)
                *error = "Could not unregister the SMB filesystem";
            return false;
        }
        released->state.store(SmbConnectionState::Disconnected, std::memory_order_release);
        s_smb_status[id]={SmbConnectionState::Disconnected,{}};
        s_smb_mounts.erase(iterator);
        // Closing the connection can wait on the network for the timeout: not on the caller's
        // (the UI) thread. A callback that pinned the mount before RemoveDevice keeps it until it
        // returns.
        s_smb_closing.push_back(std::move(released));
    }
    if (EnsureKeeper())
        KickKeeper();
    else
        CloseUnmountedSmb();
    return true;
}

bool IsSmbMounted(const std::string &id) {
    std::lock_guard lock(s_mount_mutex);
    // One whose connection dropped is not, until the keeper (or MountSmb) connects it again
    return std::any_of(s_smb_mounts.begin(), s_smb_mounts.end(),
        [&id](const std::shared_ptr<SmbMount> &mount) {
            return mount->config.id == id && !mount->lost.load(std::memory_order_acquire);
        });
}

SmbConnectionState GetSmbConnectionState(const std::string &id) {
    std::lock_guard lock(s_mount_mutex);
    const auto found = std::find_if(s_smb_mounts.begin(), s_smb_mounts.end(),
        [&id](const std::shared_ptr<SmbMount> &mount) { return mount->config.id == id; });
    if(found!=s_smb_mounts.end())return (*found)->state.load(std::memory_order_acquire);
    const auto status=s_smb_status.find(id);
    return status==s_smb_status.end()?SmbConnectionState::Disconnected:status->second.state;
}

bool ReconnectSmb(const std::string &id, std::string *error, const std::atomic_bool *cancel) {
    ClearError(error);
    SmbShare config;
    {
        std::lock_guard lock(s_mount_mutex);
        const auto found = std::find_if(s_smb_mounts.begin(), s_smb_mounts.end(),
            [&id](const std::shared_ptr<SmbMount> &mount) { return mount->config.id == id; });
        if (found == s_smb_mounts.end()) {
            if (error) *error = "The SMB share is not mounted";
            return false;
        }
        config = (*found)->config;
        (*found)->state.store(SmbConnectionState::Reconnecting, std::memory_order_release);
        s_smb_status[id]={SmbConnectionState::Reconnecting,{}};
    }
    // What a reconnect that did not happen leaves: Connected, unless the connection had dropped
    const auto restore = [&id](const std::string &reason, SmbConnectionState unmounted) {
        std::lock_guard lock(s_mount_mutex);
        const auto active=std::find_if(s_smb_mounts.begin(),s_smb_mounts.end(),
          [&id](const std::shared_ptr<SmbMount>&mount){return mount->config.id==id;});
        SmbConnectionState state=unmounted;
        if(active!=s_smb_mounts.end()){
            state=(*active)->lost.load(std::memory_order_acquire)?SmbConnectionState::Failed:SmbConnectionState::Connected;
            (*active)->state.store(state,std::memory_order_release);
        }
        s_smb_status[id]={state,reason};
    };
    if (cancel && cancel->load(std::memory_order_acquire)) {
        if (error) *error = "SMB reconnect cancelled";
        restore("SMB reconnect cancelled", SmbConnectionState::Disconnected);
        return false;
    }
    std::string unmountError;
    if (!UnmountSmb(id, &unmountError)) {
        if (error) *error = unmountError;
        restore(unmountError, SmbConnectionState::Failed);
        return false;
    }
    if (cancel && cancel->load(std::memory_order_acquire)) {
        if (error) *error = "SMB reconnect cancelled";
        SetSmbStatus(id,SmbConnectionState::Disconnected,"SMB reconnect cancelled");
        return false;
    }
    return MountSmb(config, error, cancel);
}

void Shutdown() {
    SetUsbStatusCallback(nullptr);
    // The keeper first: a reconnect it is making stops at once (s_keeper_stop is its cancel)
    {
        std::thread keeper;
        {
            std::lock_guard lock(s_keeper_mutex);
            s_keeper_stop.store(true, std::memory_order_release);
            keeper = std::move(s_keeper);
        }
        s_keeper_wake.notify_all();
        if (keeper.joinable())
            keeper.join();
    }
    std::vector<std::shared_ptr<SmbMount>> removed;
    {
        std::lock_guard lock(s_mount_mutex);
        s_shutdown_requested = true;
        auto iterator = s_smb_mounts.begin();
        while (iterator != s_smb_mounts.end()) {
            const std::shared_ptr<SmbMount> mount=*iterator;
            mount->retired.store(true,std::memory_order_release);
            SmbDevice *device=mount->device;
            if(!device){
                mount->retired.store(false,std::memory_order_release);
                std::fprintf(stderr,"Vita3K launcher: could not unregister SMB device %s\n",
                    "<missing>");
                ++iterator;
                continue;
            }
            std::shared_ptr<SmbMount> registered=std::move(device->mount);
            if(RemoveDevice(device->root_path.c_str())<0){
                device->mount=std::move(registered);
                mount->retired.store(false,std::memory_order_release);
                std::fprintf(stderr,"Vita3K launcher: could not unregister SMB device %s\n",
                    device->root_path.c_str());
                ++iterator;
                continue;
            }
            mount->state.store(SmbConnectionState::Disconnected,std::memory_order_release);
            removed.emplace_back(mount);
            iterator = s_smb_mounts.erase(iterator);
        }

        if (s_usb_initialized) {
            usbHsFsSetPopulateCallback(nullptr, nullptr);
            usbHsFsExit();
            s_usb_initialized = false;
            {
                std::lock_guard usb_lock(s_usb_mutex);
                s_usb_devices.clear();
            }
            s_usb_generation.fetch_add(1, std::memory_order_release);
        }
    }
    for(const std::shared_ptr<SmbMount> &mount:removed){
        std::lock_guard io_lock(mount->io_mutex);
    }
    removed.clear();
    CloseUnmountedSmb();
}

} // namespace Vita3KLauncher::Storage
