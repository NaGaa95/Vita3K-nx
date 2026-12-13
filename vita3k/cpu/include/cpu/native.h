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

#ifdef VITA3K_NATIVE_CPU

#include <cstddef>
#include <cstdint>
#include <span>

// Native execution (native_cpu.cpp): code placed in guest memory, ARM state.
// An import veneer reports a call to the import `nid` and resumes in the
// caller; import stubs branch to it. The halt code ends a guest function
// that returns to it.
inline constexpr std::size_t NATIVE_IMPORT_VENEER_SIZE = 5 * sizeof(uint32_t);
inline constexpr std::size_t NATIVE_HALT_CODE_SIZE = 2 * sizeof(uint32_t);
void native_make_import_veneer(uint32_t *veneer, uint32_t nid);
void native_make_halt_code(uint32_t *code);
// What goes before the veneer of a short import that runs in the guest; empty for the others
std::span<const uint32_t> native_import_code(uint32_t nid);
// Turns the guest's reads of its TLS register into reads of the one native
// execution loads for it; returns how many were rewritten.
std::size_t native_patch_tls_reads(uint8_t *code, std::size_t size);
// Upgrades bare ARMv7 LDREX*/STREX* pairs (without a nearby DMB) to ARMv8
// AArch32 acquire/release LDAEX*/STLEX* pairs; returns how many pairs were rewritten.
std::size_t native_patch_exclusives(uint8_t *code, std::size_t size);

#endif
