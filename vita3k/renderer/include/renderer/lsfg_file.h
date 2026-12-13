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

// Where Lossless.dll (frame generation, from the user's own copy of Lossless Scaling) is on the
// SD card: config/lsfg, the folder homebrew shares it in, or Vista's own folder, where it went
// before 1.0.0-rc11.

#pragma once

#include <cstdio>

#include <sys/stat.h>
#include <unistd.h>

namespace renderer::lsfg_file {

constexpr const char *SHARED_PATH = "sdmc:/config/lsfg/Lossless.dll";
constexpr const char *OWN_PATH = VITA3K_SWITCH_SD_DIR "lsfg/Lossless.dll";

inline bool exists(const char *path) {
    struct stat info {};
    return stat(path, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0;
}

// The shared one first; its path when there is none, to say where it goes.
inline const char *path() {
    return !exists(SHARED_PATH) && exists(OWN_PATH) ? OWN_PATH : SHARED_PATH;
}

inline bool is_installed() {
    return exists(SHARED_PATH) || exists(OWN_PATH);
}

// Vista's copy moves to the shared folder. A file that is there already is never replaced.
inline bool share() {
    if (exists(SHARED_PATH) || !exists(OWN_PATH))
        return false;
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/lsfg", 0777);
    if (std::rename(OWN_PATH, SHARED_PATH) != 0)
        return false;
    rmdir(VITA3K_SWITCH_SD_DIR "lsfg"); // stays when something else is in it
    return true;
}

// Vista's copy, only while the shared folder has one.
inline bool delete_own() {
    if (!exists(SHARED_PATH) || std::remove(OWN_PATH) != 0)
        return false;
    rmdir(VITA3K_SWITCH_SD_DIR "lsfg");
    return true;
}

} // namespace renderer::lsfg_file
