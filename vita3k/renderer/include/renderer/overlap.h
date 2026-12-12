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

#include <gxm/types.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

struct MemState;

namespace renderer {

struct GxmRecordState;

struct Point {
    float x;
    float y;
};

// Fragment programs that blend by themselves must see what earlier triangles of the draw wrote (overlapping letters).
// Cuts such a draw so that no triangle overlaps another one of its part.
class OverlapCutter {
public:
    struct Part {
        uint32_t first_index;
        uint32_t index_count;
    };
    // The parts to draw, with a barrier between them. Only flat triangles (text, menus) are cut.
    std::span<const Part> cut_draw(const GxmRecordState &record, const MemState &mem, const void *indices, SceGxmPrimitiveType type, SceGxmIndexFormat format, uint32_t count, int32_t base_vertex);

    // three points for each triangle
    std::vector<Point> corners;

    // the first triangle after each part
    std::span<const uint32_t> cut();

private:
    // false if they are not flat
    bool read_flat_triangles(const GxmRecordState &record, const MemState &mem, const void *indices, bool is_strip, SceGxmIndexFormat format, size_t count, int32_t base_vertex);
    void find_ends();

    std::vector<Point> points;
    std::vector<Part> parts;
    std::vector<uint32_t> ends;

    struct Box {
        float left;
        float right;
        float top;
        float bottom;
    };
    std::vector<Box> boxes;
    // A triangle is only compared with the earlier ones of the grid cells it covers. One over more
    // cells than MAX_CELLS is in wide instead, compared with every triangle of the part.
    static constexpr uint32_t MAX_GRID_SIDE = 64;
    static constexpr uint32_t MAX_CELLS = 64;
    std::vector<std::vector<uint32_t>> cells;
    std::vector<uint32_t> used_cells;
    std::vector<uint32_t> wide;
    std::vector<uint32_t> members;
    // the last triangle each one was compared with, so that one in several cells is compared once
    std::vector<uint32_t> compared_with;

    // Games draw the same text and menus every frame: the ends of the last draws, by their triangles.
    static constexpr uint32_t CACHE_SIZE = 64;
    static constexpr uint32_t CACHE_MIN_TRIANGLES = 32;
    struct CachedEnds {
        uint64_t hash = 0;
        uint32_t count = 0;
        std::vector<uint32_t> ends;
    };
    std::array<CachedEnds, CACHE_SIZE> cache;
};

} // namespace renderer
