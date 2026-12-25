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

#include <renderer/deko3d/lsfg.h>
#include <renderer/deko3d/mako_post.h>
#include <renderer/deko3d/shader_cache.h>
#include <renderer/deko3d/surface_cache.h>
#include <renderer/deko3d/types.h>

#include <array>
#include <string_view>

namespace renderer::deko3d {

struct DKState;

class ScreenRenderer {
public:
    DKState &state;

    static constexpr uint32_t MAX_IMAGE_COUNT = 3;
    DkSwapchain swapchain = nullptr;
    std::array<Image, MAX_IMAGE_COUNT> images;
    uint32_t width = 0;
    uint32_t height = 0;
    // -1 when none is acquired
    int image_index = -1;
    // the swapchain image, or the one that frames are generated from
    Image *target = nullptr;
    // false when the last frame is shown again
    bool is_new_frame = false;
    float frame_aspect = static_cast<float>(DEFAULT_RES_WIDTH) / DEFAULT_RES_HEIGHT;
    int swap_interval = 1;

    // for frames the game wrote itself to its memory
    Image vita_surface;

    explicit ScreenRenderer(DKState &state);

    bool create();
    void cleanup();

    // false when the frame is to be skipped
    bool acquire_target();
    void begin_frame();
    void render(uint32_t slot, const Viewport &viewport);
    void swap_window();
    void set_filter(const std::string_view &filter);
    void set_vsync(bool enable);
    DisplayRect frame_rect() const;
    // returns the slot of its image, the blank one if the game has freed the frame since
    uint32_t upload_frame(MemState &mem, Address address, uint32_t frame_width, uint32_t frame_height, uint32_t pitch);

private:
    enum struct Filter {
        Nearest,
        Bilinear,
        Bicubic,
        Fxaa,
        Fsr
    };
    Filter filter = Filter::Bilinear;

    Shader vertex_shader;
    std::array<Shader, 4> fragment_shaders;
    bool shaders_loaded = false;

    // FSR 1.0 upscales to this image, then sharpens it on the screen. Larger frames are only sharpened,
    // or reduced to this image first
    Shader fsr_easu_shader;
    Shader fsr_rcas_shader;
    Shader fsr_sharpen_shader;
    Image fsr_image;

    FrameGeneration frame_generation;
    MakoPostProcessor mako_post;
    int applied_swap_interval = 1;

    bool create_swapchain();
    void destroy_swapchain();
    bool load_shaders();
    void load_fsr_shaders();
    void apply_swap_interval(int interval);
    // -1 when there is none
    int acquire_image();
    bool show_image(const DkImage &image);

    struct Area {
        float x, y, width, height;
    };
    void draw(const Shader &fragment_shader, uint32_t slot, uint32_t sampler_slot, const Viewport &viewport, const Area &area,
        uint32_t target_width, uint32_t target_height, const void *fragment_params = nullptr, uint32_t fragment_params_size = 0);
    bool render_fsr(uint32_t slot, const Viewport &viewport);
};

} // namespace renderer::deko3d
