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

#include <cstdint>

struct Atrac9FastState;

Atrac9FastState *atrac9_fast_create(int channel_count);
void atrac9_fast_destroy(Atrac9FastState *state);
void atrac9_fast_flush(Atrac9FastState *state);
void atrac9_fast_export_prev(const Atrac9FastState *state, double (&dest)[2][256]);
void atrac9_fast_load_prev(Atrac9FastState *state, const double (&src)[2][256]);

// Decodes one ATRAC9 frame using LibAtrac9's bit-exact frame unpacker followed
// by a float32 (+ ARM NEON) dequantize, scale, BEX, IMDCT, and PCM16 pipeline.
int atrac9_fast_decode(void *handle, Atrac9FastState *state, const uint8_t *audio, int audio_bytes, int16_t *pcm_out, int *bytes_used);
