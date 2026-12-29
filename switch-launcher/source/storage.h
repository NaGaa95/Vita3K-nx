// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <atomic>
#include <string>
#include <vector>

namespace Vita3KLauncher::Storage {

struct SmbShare {
    // Part of the device name: up to 16 letters, digits and underscores
    std::string id;
    std::string name;
    std::string server;
    std::string share;
    std::string path;
    std::string user;
    std::string password;
    std::string domain;
    bool auto_mount = true;
};

struct Location {
    // The root, with a slash at the end. (umsN: can be another drive the next time.)
    std::string path;
    std::string label;
    // Of the volume, always the same
    std::string id;
};

struct UsbSnapshot {
    std::uint64_t generation = 0;
    std::vector<Location> locations;
};

using UsbStatusCallback = void (*)(void *user_data);

enum class SmbConnectionState { Disconnected, Connecting, Connected, Reconnecting, Failed };

bool InitializeUsb(std::string *error = nullptr);
std::uint64_t UsbStatusGeneration();
void SetUsbStatusCallback(UsbStatusCallback callback, void *user_data = nullptr);
UsbSnapshot GetUsbSnapshot();
std::vector<Location> ListUsbLocations();
// A drive of the Switch 2 can't be ejected: it can be unplugged as soon as nothing is written to it.
#ifdef __SWITCH2__
inline constexpr bool CanEjectUsb = false;
#else
inline constexpr bool CanEjectUsb = true;
#endif
bool SafelyEjectUsb(const std::string &id, std::string *error = nullptr);

// Mounts a share as v3ksmb_<id>:/. The sockets have to stay initialized. A connection that drops is noticed (a failed
// request, or an echo every 30 s) and made again by a background thread; the status callback tells of it. Open files go
// on being read then.
bool MountSmb(const SmbShare &share, std::string *error = nullptr,
              const std::atomic_bool *cancel = nullptr);
// Returns at once: the connection is closed in the background.
bool UnmountSmb(const std::string &id, std::string *error = nullptr);
// False for a share whose connection dropped (Failed, or Reconnecting while it
// is being connected again).
bool IsSmbMounted(const std::string &id);
SmbConnectionState GetSmbConnectionState(const std::string &id);
std::string SmbRootPath(const std::string &id);
std::string SmbBrowsePath(const SmbShare &share);

// At the end: closes all of it.
void Shutdown();

} // namespace Vita3KLauncher::Storage
