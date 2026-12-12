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

// Which Vista this is. Settings > System shows it, and the check for updates
// (switch_update.cpp) compares it with the newest release on GitHub
// (aks796/Vista, tagged "v" + VISTA_VERSION).
//
// VISTA_VERSION: the release this build is, or for a beta the release it
// leads to. VISTA_BETA: a beta's build number (its rNNN), 0 for the release
// itself. A beta counts as older than the release it leads to, so its testers
// are told when that release comes out.
#define VISTA_VERSION "1.0.0-rc12"
#define VISTA_BETA 0
