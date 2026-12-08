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
        const float length = std::hypot(to.x - from.x, to.y - from.y);
        const float side = cross(from, to, a[(i + 2) % 3]) > 0.0f ? 1.0f : -1.0f;
        const float reach = std::max({ side * cross(from, to, b[0]), side * cross(from, to, b[1]), side * cross(from, to, b[2]) });
        if (reach <= tolerance * length)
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
        const bool has_sides = record.cull_mode != SCE_GXM_CULL_NONE || record.two_sided == SCE_GXM_TWO_SIDED_ENABLED;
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

    Point low = corners[0];
    Point high = corners[0];
    for (const Point &corner : corners) {
        low = { std::min(low.x, corner.x), std::min(low.y, corner.y) };
        high = { std::max(high.x, corner.x), std::max(high.y, corner.y) };
    }
    const float width = high.x - low.x;
    const float tolerance = std::max(width, high.y - low.y) * 1e-5f;
    if (!std::isfinite(tolerance) || tolerance <= 0.0f) {
        ends.push_back(count);
        return ends;
    }
    const float columns_per_unit = width > 0.0f ? COLUMN_COUNT / width : 0.0f;

    for (std::vector<uint32_t> &column : columns)
        column.clear();
    for (uint32_t i = 0; i < count; i++) {
        const Point *const triangle = &corners[i * 3];
        // draws nothing
        const float area = std::abs(cross(triangle[0], triangle[1], triangle[2]));
        if (!(area > tolerance * tolerance))
            continue;

        const auto [left, right] = std::minmax({ triangle[0].x, triangle[1].x, triangle[2].x });
        const auto [top, bottom] = std::minmax({ triangle[0].y, triangle[1].y, triangle[2].y });
        const uint32_t first_column = std::min(static_cast<uint32_t>((left - low.x) * columns_per_unit), COLUMN_COUNT - 1);
        const uint32_t last_column = std::min(static_cast<uint32_t>((right - low.x) * columns_per_unit), COLUMN_COUNT - 1);

        const auto overlaps = [&](const uint32_t other_index) {
            const Point *const other = &corners[other_index * 3];
            if (std::max({ other[0].x, other[1].x, other[2].x }) <= left || std::min({ other[0].x, other[1].x, other[2].x }) >= right
                || std::max({ other[0].y, other[1].y, other[2].y }) <= top || std::min({ other[0].y, other[1].y, other[2].y }) >= bottom)
                return false;
            return !is_separated(triangle, other, tolerance) && !is_separated(other, triangle, tolerance);
        };
        bool is_covering = false;
        for (uint32_t column = first_column; column <= last_column && !is_covering; column++)
            is_covering = std::ranges::any_of(columns[column], overlaps);

        if (is_covering) {
            if (ends.size() + 1 >= MAX_PARTS)
                break;
            ends.push_back(i);
            for (std::vector<uint32_t> &column : columns)
                column.clear();
        }
        for (uint32_t column = first_column; column <= last_column; column++)
            columns[column].push_back(i);
    }
    ends.push_back(count);
    return ends;
}

} // namespace renderer
