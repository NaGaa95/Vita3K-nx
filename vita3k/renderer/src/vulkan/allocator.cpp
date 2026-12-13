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

// Build allocator implementations.
#ifdef VITA3K_SWITCH32
// GPU memory shares the ~950 MiB heap with the emulator. NVK's heap is under
// 1 GiB, so VMA would cut it into blocks of an eighth (about 90 MiB) and keep an
// empty one per memory type; Angry Birds held ~100 MiB in unused block space.
// Treat it as a large heap with 16 MiB blocks: allocations past 8 MiB (the
// Double Buffer copies) get exact dedicated memory, and slack stays small.
#define VMA_SMALL_HEAP_MAX_SIZE 0ull
#define VMA_DEFAULT_LARGE_HEAP_BLOCK_SIZE (16ull * 1024 * 1024)
#endif
#define VMA_IMPLEMENTATION
#include <renderer/vulkan/types.h>

// Provide storage for the dynamic loader
VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE
