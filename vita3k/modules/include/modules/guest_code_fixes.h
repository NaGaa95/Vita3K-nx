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

struct EmuEnvState;
struct SceKernelModuleInfo;

// Fixes for bugs in the games' own libraries (and firmware modules) that real
// hardware's timing hides, applied to a module's code as it loads. Each fix
// names its module and the exact bytes it replaces, so a different build of
// the library is left alone. From Vita3K-Plus (nckstwrt).
void apply_guest_code_fixes(EmuEnvState &emuenv, const SceKernelModuleInfo &module);

// Need for Speed Most Wanted runs at 60 fps with the vblank above 60 Hz: after the
// rate changed, with the game paused.
void update_guest_frame_rate(EmuEnvState &emuenv);
