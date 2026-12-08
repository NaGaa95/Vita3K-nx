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

#include <memory>

namespace overlay {
class display_manager;
}

namespace renderer::deko3d {

struct DKState;

class OverlayRenderer {
public:
    OverlayRenderer();
    ~OverlayRenderer();

    bool init(DKState &state);
    void destroy();

    // uploads what the overlays need, before the frame is drawn
    void prepare(const overlay::display_manager &manager, float viewport_w, float viewport_h);
    // draws them in the bound target, over the area of the frame
    void render(uint32_t target_width, uint32_t target_height, float viewport_x, float viewport_y, float viewport_w, float viewport_h);

private:
    struct Data;
    std::unique_ptr<Data> data;
};

} // namespace renderer::deko3d
