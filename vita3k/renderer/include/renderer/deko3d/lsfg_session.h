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

namespace renderer::deko3d {

// LSFG frame generation (Adaptive / Fixed 2x-4x) for Deko3D / Drako3D. Any thread can call these.
namespace lsfg {

// Ready when prepare (frame generation on in Settings, for every game or for this one, with
// Lossless.dll on the card), and on from the start when start_on (turned on for this game with the
// quick menu's button).
void begin_session(bool prepare, bool start_on, float flow_scale, bool performance_mode, bool output_120hz);
void end_session();
// the game was started with it
bool is_session_prepared();
bool is_available();
bool is_enabled();
bool is_preparing();
bool is_high_rate_passthrough();
bool request_enabled(bool enabled);

} // namespace lsfg

} // namespace renderer::deko3d
