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

#include <renderer/deko3d/lsfg_session.h>
#include <renderer/deko3d/types.h>

#include <LSFGFrameGenerator.h>
#include <LSFGFramePacer.h>
#include <LSFGShaders.h>

#include <pthread.h>

#include <atomic>
#include <memory>
#include <string>

namespace renderer::deko3d {

struct DKState;

// The part of LSFG 2x that runs on the render thread
class FrameGeneration {
public:
    explicit FrameGeneration(DKState &state)
        : state(state) {}

    // the image to draw the frame on, null when no frame is generated
    Image *begin_frame(uint32_t width, uint32_t height);
    // shows the image, after a generated one for a new frame
    template <typename Show>
    void present(bool new_frame, const Show &show) {
        const DkImage *const real = display_input;
        const DkImage *const generated = generate(new_frame);
        const uint64_t start = now_ns();
        if (!generated || show(*generated)) {
            if (generated)
                count_generated();
            if (real)
                show(*real);
        }
        pacer.PresentTime(now_ns() - start);
    }
    // for frames shown without it
    void observe_frame();
    bool is_generating() const { return generating; }

    // the GPU must be idle
    void destroy();
    void cleanup();

private:
    DKState &state;

    std::unique_ptr<Deko3DLSFG::FrameGenerator> generator;
    Deko3DLSFG::FramePacer pacer;
    Image display;
    const DkImage *display_input = nullptr;
    bool generating = false;
    bool failed = false;

    // the shaders of Lossless.dll are compiled once and cached
    std::string shader_directory;
    pthread_t preparation_thread{};
    bool is_preparing = false;
    std::atomic<bool> cancel_preparation{ false };
    std::atomic<bool> preparation_done{ false };
    Deko3DLSFG::PreparedShaders prepared;

    static uint64_t now_ns();
    static void *prepare(void *self);
    void update_shaders();
    void update_display_rate(bool enabled);
    const DkImage *generate(bool new_frame);
    // for the performance overlay
    void count_generated();
};

} // namespace renderer::deko3d
