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

// Ports that carry PVR_PSP2 (GrapheneCt's port of the PowerVR SGX driver:
// libgpu_es4_ext, libIMGEGL, libGLESv1_CM, libGLESv2, libpvrPSP2_WSEGL) drive
// the Vita's GPU through it, which the emulator does not have. Their modules
// are not loaded: their EGL and OpenGL ES functions are answered here with
// the host's own (Mesa's EGL and OpenGL ES on the 32-bit Switch build), on
// the game's thread, and each frame a window surface shows is copied into a
// Vita framebuffer.

#include <module/module.h>
#include <modules/pvr_psp2.h>

// A host GL function by name (Mesa's dispatch, which follows the context the
// thread has current); null where the build has no host OpenGL ES.
void *pvr_gl_proc(const char *name);
// A GL function the host could not give: logged once.
void pvr_gl_missing(const char *name);
