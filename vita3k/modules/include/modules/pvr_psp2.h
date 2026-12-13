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

// PowerVR driver ports (PVR_PSP2, modules/PvrPsp2): what the rest of Vita3K asks.

#include <string>

struct EmuEnvState;

// One of the driver's modules (by file name, from any folder): not loaded.
bool pvr_psp2_is_driver_module(const std::string &module_path);
// The installed app at `app_dir` brings the driver (in sce_module or module), and
// this build answers it.
bool pvr_psp2_app_uses_driver(const std::string &app_dir);
// Before a game starts: if the app (ux0:app/<app_path>) brings the driver,
// Vista's renderer is Vulkan (so the game's OpenGL ES context is the only one
// on Mesa's nouveau driver) and its threads get 1 MiB host stacks (Mesa
// compiles shaders on them). True if it does.
bool pvr_psp2_prepare_launch(EmuEnvState &emuenv, const std::string &app_path);
