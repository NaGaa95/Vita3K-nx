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

#include <renderer/overlap.h>

#include <renderer/types.h>

#include <gxm/functions.h>
#include <mem/functions.h>
#include <util/float_to_half.h>

#include <xxhash.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace renderer {

// the rest of the draw is not cut
constexpr size_t MAX_PARTS = 2048;

static float cross(const Point &a, const Point &b, const Point &c) {
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

// Whether an edge of a has b on its other side. Triangles that share an edge or a corner do not overlap.
static bool is_separated(const Point *a, const Point *b, float tolerance) {
    for (int i = 0; i < 3; i++) {
        const Point &from = a[i];
        const Point &to = a[(i + 1) % 3];
        const float side = cross(from, to, a[(i + 2) % 3]) > 0.0f ? 1.0f : -1.0f;
        const float reach = std::max({ side * cross(from, to, b[0]), side * cross(from, to, b[1]), side * cross(from, to, b[2]) });
        // reach <= tolerance * the edge's length, squared: the Switch's math library takes a square root in software
        if (reach <= 0.0f)
            return true;
        const float dx = to.x - from.x;
        const float dy = to.y - from.y;
        if (reach * reach <= tolerance * tolerance * (dx * dx + dy * dy))
            return true;
    }
    return false;
}

// null if it is not known
static const SceGxmVertexAttribute *position_attribute(const SceGxmVertexProgram &vertex_program, const MemState &mem) {
    const SceGxmProgram &program = *vertex_program.program.get(mem);
    const SceGxmProgramParameter *const parameters = program.program_parameters();
    uint32_t register_index = UINT32_MAX;
    for (uint32_t i = 0; i < program.parameter_count; i++) {
        if (parameters[i].category == SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE && parameters[i].semantic == SCE_GXM_PARAMETER_SEMANTIC_POSITION)
            register_index = std::min(register_index, static_cast<uint32_t>(parameters[i].resource_index));
    }
    const SceGxmVertexAttribute *position = nullptr;
    for (const SceGxmVertexAttribute &attribute : vertex_program.attributes) {
        // programs without names have it first
        if (register_index == UINT32_MAX ? !position || attribute.regIndex < position->regIndex : attribute.regIndex == register_index)
            position = &attribute;
    }
    return position;
}

bool OverlapCutter::read_flat_triangles(const GxmRecordState &record, const MemState &mem, const void *indices, const bool is_strip, SceGxmIndexFormat format, size_t count, int32_t base_vertex) {
    const SceGxmVertexProgram &vertex_program = *record.vertex_program.get(mem);
    const SceGxmVertexAttribute *const attribute = position_attribute(vertex_program, mem);
    if (!attribute || attribute->componentCount < 2)
        return false;
    const SceGxmVertexStream &stream = vertex_program.streams[attribute->streamIndex];
    const Ptr<const uint8_t> data = record.vertex_streams[attribute->streamIndex].data.cast<const uint8_t>();
    if (!data || stream.stride == 0 || base_vertex < 0 || gxm::is_stream_instancing(SceGxmIndexSource(stream.indexSource)))
        return false;

    const uint32_t component_size = attribute->format == SCE_GXM_ATTRIBUTE_FORMAT_F32 ? 4 : 2;
    const uint32_t size = attribute->componentCount * component_size;
    const auto index_at = [&](size_t i) -> size_t {
        return format == SCE_GXM_INDEX_FORMAT_U16 ? static_cast<const uint16_t *>(indices)[i] : static_cast<const uint32_t *>(indices)[i];
    };
    size_t max_index = 0;
    for (size_t i = 0; i < count; i++)
        max_index = std::max(max_index, index_at(i));
    const uint64_t last = uint64_t(max_index) + base_vertex;
    const uint64_t end = last * stream.stride + attribute->offset + size;
    if (end > UINT32_MAX || !is_valid_addr_range_size(mem, data.address(), static_cast<uint32_t>(end)))
        return false;

    const auto read = [&]<typename T>(T, const auto &to_float) {
        const uint8_t *const first = data.get(mem) + attribute->offset + size_t(base_vertex) * stream.stride;
        // games pack another value in the fourth component
        const bool has_depth = attribute->componentCount > 2;
        T depth{};
        std::vector<Point> &destination = is_strip ? points : corners;
        destination.resize(count);
        for (size_t i = 0; i < count; i++) {
            T values[3]{};
            memcpy(values, first + index_at(i) * stream.stride, (has_depth ? 3 : 2) * sizeof(T));
            if (i == 0)
                depth = values[2];
            else if (depth != values[2])
                return false;
            destination[i] = { to_float(values[0]), to_float(values[1]) };
        }
        if (is_strip) {
            corners.clear();
            for (size_t i = 0; i + 2 < count; i++)
                corners.insert(corners.end(), { points[i], points[i + 1], points[i + 2] });
        }
        return true;
    };
    switch (attribute->format) {
    case SCE_GXM_ATTRIBUTE_FORMAT_F32:
        return read(float{}, [](float value) { return value; });
    case SCE_GXM_ATTRIBUTE_FORMAT_F16:
        return read(uint16_t{}, [](uint16_t value) { return util::decode_flt16(value); });
    case SCE_GXM_ATTRIBUTE_FORMAT_S16:
    case SCE_GXM_ATTRIBUTE_FORMAT_S16N:
        return read(int16_t{}, [](int16_t value) { return static_cast<float>(value); });
    case SCE_GXM_ATTRIBUTE_FORMAT_U16:
    case SCE_GXM_ATTRIBUTE_FORMAT_U16N:
        return read(uint16_t{}, [](uint16_t value) { return static_cast<float>(value); });
    default:
        return false;
    }
}

std::span<const OverlapCutter::Part> OverlapCutter::cut_draw(const GxmRecordState &record, const MemState &mem, const void *indices, const SceGxmPrimitiveType type, const SceGxmIndexFormat format, const uint32_t count, const int32_t base_vertex) {
    parts.clear();
    const bool is_strip = type == SCE_GXM_PRIMITIVE_TRIANGLE_STRIP;
    const uint32_t used_count = is_strip ? count : count - count % 3;
    uint32_t first_index = 0;
    if ((is_strip || type == SCE_GXM_PRIMITIVE_TRIANGLES) && used_count >= 6 && read_flat_triangles(record, mem, indices, is_strip, format, used_count, base_vertex)) {
        // only links two others
        const auto is_empty = [&](const uint32_t triangle) {
            const Point *const corner = &corners[size_t(triangle) * 3];
            const auto same = [](const Point &a, const Point &b) { return a.x == b.x && a.y == b.y; };
            return same(corner[0], corner[1]) || same(corner[1], corner[2]) || same(corner[0], corner[2]);
        };
        const bool has_sides = (!record.viewport_flat && record.cull_mode != SCE_GXM_CULL_NONE) || record.two_sided == SCE_GXM_TWO_SIDED_ENABLED;
        const std::span<const uint32_t> part_ends = cut();
        for (const uint32_t end : part_ends.first(part_ends.size() - 1)) {
            if (!is_strip) {
                parts.push_back({ first_index, end * 3 - first_index });
                first_index = end * 3;
                continue;
            }
            // Every other triangle of a strip is turned around: a part has to start on an even one
            const bool is_odd = end % 2 != 0;
            const bool starts_before = is_odd && is_empty(end - 1);
            if (is_odd && !starts_before && has_sides)
                continue;
            parts.push_back({ first_index, end + 2 - first_index });
            first_index = end - starts_before;
        }
    }
    parts.push_back({ first_index, count - first_index });
    return parts;
}

std::span<const uint32_t> OverlapCutter::cut() {
    ends.clear();
    const uint32_t count = static_cast<uint32_t>(corners.size() / 3);
    if (count == 0)
        return ends;
    if (count < CACHE_MIN_TRIANGLES) {
        find_ends();
        return ends;
    }

    const uint64_t hash = XXH3_64bits(corners.data(), size_t(count) * 3 * sizeof(Point));
    CachedEnds &cached = cache[hash % CACHE_SIZE];
    if (cached.hash == hash && cached.count == count) {
        ends.assign(cached.ends.begin(), cached.ends.end());
        return ends;
    }
    find_ends();
    cached.hash = hash;
    cached.count = count;
    cached.ends.assign(ends.begin(), ends.end());
    return ends;
}

void OverlapCutter::find_ends() {
    const uint32_t count = static_cast<uint32_t>(corners.size() / 3);
    Point low = corners[0];
    Point high = corners[0];
    for (const Point &corner : corners) {
        low = { std::min(low.x, corner.x), std::min(low.y, corner.y) };
        high = { std::max(high.x, corner.x), std::max(high.y, corner.y) };
    }
    const float width = high.x - low.x;
    const float height = high.y - low.y;
    const float tolerance = std::max(width, height) * 1e-5f;
    if (!std::isfinite(tolerance) || tolerance <= 0.0f) {
        ends.push_back(count);
        return;
    }

    // about two triangles a cell, cells about as wide as they are high (a line of text is long and low)
    const uint32_t cell_count = std::clamp(count / 2, 1u, MAX_GRID_SIDE * MAX_GRID_SIDE);
    uint32_t column_count = 1;
    while (column_count < MAX_GRID_SIDE && float(column_count * column_count) * height < float(cell_count) * width)
        column_count++;
    const uint32_t row_count = std::clamp(cell_count / column_count, 1u, MAX_GRID_SIDE);
    const float columns_per_unit = width > 0.0f ? column_count / width : 0.0f;
    const float rows_per_unit = height > 0.0f ? row_count / height : 0.0f;
    if (cells.size() < size_t(column_count) * row_count)
        cells.resize(size_t(column_count) * row_count);
    boxes.resize(count);
    compared_with.assign(count, UINT32_MAX);
    const auto start_part = [&] {
        for (const uint32_t cell : used_cells)
            cells[cell].clear();
        used_cells.clear();
        wide.clear();
        members.clear();
    };

    for (uint32_t i = 0; i < count; i++) {
        const Point *const triangle = &corners[size_t(i) * 3];
        // draws nothing
        const float area = std::abs(cross(triangle[0], triangle[1], triangle[2]));
        if (!(area > tolerance * tolerance))
            continue;

        const auto [left, right] = std::minmax({ triangle[0].x, triangle[1].x, triangle[2].x });
        const auto [top, bottom] = std::minmax({ triangle[0].y, triangle[1].y, triangle[2].y });
        boxes[i] = { left, right, top, bottom };
        const uint32_t first_column = std::min(static_cast<uint32_t>((left - low.x) * columns_per_unit), column_count - 1);
        const uint32_t last_column = std::min(static_cast<uint32_t>((right - low.x) * columns_per_unit), column_count - 1);
        const uint32_t first_row = std::min(static_cast<uint32_t>((top - low.y) * rows_per_unit), row_count - 1);
        const uint32_t last_row = std::min(static_cast<uint32_t>((bottom - low.y) * rows_per_unit), row_count - 1);
        const bool is_wide = (last_column - first_column + 1) * (last_row - first_row + 1) > MAX_CELLS;

        const auto overlaps = [&](const uint32_t other_index) {
            const Box &other = boxes[other_index];
            if (other.right <= left || other.left >= right || other.bottom <= top || other.top >= bottom)
                return false;
            const Point *const other_triangle = &corners[size_t(other_index) * 3];
            return !is_separated(triangle, other_triangle, tolerance) && !is_separated(other_triangle, triangle, tolerance);
        };
        bool is_covering;
        if (is_wide)
            is_covering = std::ranges::any_of(members, overlaps);
        else {
            is_covering = std::ranges::any_of(wide, overlaps);
            for (uint32_t row = first_row; row <= last_row && !is_covering; row++) {
                for (uint32_t column = first_column; column <= last_column && !is_covering; column++) {
                    for (const uint32_t other : cells[row * column_count + column]) {
                        if (compared_with[other] == i)
                            continue;
                        compared_with[other] = i;
                        if (overlaps(other)) {
                            is_covering = true;
                            break;
                        }
                    }
                }
            }
        }

        if (is_covering) {
            if (ends.size() + 1 >= MAX_PARTS)
                break;
            ends.push_back(i);
            start_part();
        }
        members.push_back(i);
        if (is_wide) {
            wide.push_back(i);
            continue;
        }
        for (uint32_t row = first_row; row <= last_row; row++) {
            for (uint32_t column = first_column; column <= last_column; column++) {
                std::vector<uint32_t> &cell = cells[row * column_count + column];
                if (cell.empty())
                    used_cells.push_back(row * column_count + column);
                cell.push_back(i);
            }
        }
    }
    ends.push_back(count);
    start_part();
}

} // namespace renderer
