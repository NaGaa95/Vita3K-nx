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

    std::vector<Point> points;
    std::vector<Part> parts;

    // only triangles of the same columns are compared
    static constexpr uint32_t COLUMN_COUNT = 64;
    std::array<std::vector<uint32_t>, COLUMN_COUNT> columns;
    std::vector<uint32_t> ends;
};

} // namespace renderer
