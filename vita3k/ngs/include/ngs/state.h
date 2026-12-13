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

#include <mem/ptr.h>

#include <mutex>
#include <vector>

struct MemState;

namespace ngs {
class HardwareMixer;
struct VoiceDefinition;
struct System;
struct OutputPortRef;

struct State {
    Ptr<VoiceDefinition> definitions;
    std::mutex systems_mutex;
    std::vector<System *> systems;
    HardwareMixer *hw_mixer = nullptr;
};

bool init(State &ngs, MemState &mem);
void deinit(State &ngs, MemState &mem);
void note_master_state_read(System *system, const void *guest_buf, uint32_t bytes);
void note_audio_out_output(State &ngs, const OutputPortRef &port, const void *buf, uint32_t bytes);
void note_audio_out_volume(State &ngs, const void *port_token, float mix_volume);
void note_audio_out_release(State &ngs, const void *port_token);
} // namespace ngs
