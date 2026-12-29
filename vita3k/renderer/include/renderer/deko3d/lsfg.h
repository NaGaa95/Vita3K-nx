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

#include <renderer/SwitchLSFGScheduler.h>
#include <renderer/deko3d/lsfg_session.h>
#include <renderer/deko3d/types.h>

#include <LSFGFrameGenerator.h>
#include <LSFGShaders.h>

#include <pthread.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace renderer::deko3d {

struct DKState;

// The part of LSFG that runs on the render thread (supports Adaptive and Fixed 2x-4x).
class FrameGeneration {
public:
    explicit FrameGeneration(DKState &state)
        : state(state) {}

    // Starts background shader compilation/cache validation early at boot when prepared.
    void prewarm();
    // the image to draw the frame on, null when no frame is generated
    Image *begin_frame(uint32_t width, uint32_t height);
    // shows the image, after any generated ones (0..3) for a new frame
    template <typename Show>
    void present(bool new_frame, const Show &show) {
        const DkImage *const real = display_input;
        const uint32_t generated_count = generate(new_frame);
        bool ok = true;
        if (generator) {
            for (uint32_t i = 0; i < generated_count; ++i) {
                const DkImage *const generated = generator->GeneratedImage(i);
                if (!generated)
                    break;
                if (!show(*generated)) {
                    ok = false;
                    break;
                }
                count_generated();
            }
        }
        if (ok && real)
            show(*real);
    }
    // for frames shown without it
    void observe_frame();
    bool is_generating() const { return generating; }

    // the GPU must be idle
    void destroy();
    void cleanup();

private:
    struct PreparedShaderCacheEntry {
        std::string directory;
        bool used_fp16 = false;
        bool used_lsfg4 = false;
    };

    DKState &state;

    std::unique_ptr<Deko3DLSFG::FrameGenerator> generator;
    SwitchLSFGScheduler scheduler;
    Deko3DLSFG::Config active_config{};
    bool active_req_fp16 = false;
    bool active_req_lsfg4 = false;
    bool was_enabled = false;
    bool high_refresh_requested = false;
    bool last_high_rate = false;
    Image display;
    const DkImage *display_input = nullptr;
    bool generating = false;
    bool failed = false;

    // In-memory shader directory cache indexed by (performance ? 1 : 0) | (fp16 ? 2 : 0) | (lsfg4 ? 4 : 0)
    std::array<PreparedShaderCacheEntry, 8> shader_cache{};
    std::string shader_directory;
    bool prepared_fp16 = false;
    bool prepared_lsfg4 = false;
    pthread_t preparation_thread{};
    bool is_preparing = false;
    bool preparation_performance = true;
    bool preparation_fp16 = false;
    bool preparation_lsfg4 = false;
    std::atomic<bool> cancel_preparation{ false };
    std::atomic<bool> preparation_done{ false };
    Deko3DLSFG::PreparedShaders prepared;

    static double now_sec();
    static uint32_t current_refresh_hz();
    static void *prepare(void *self);
    void update_shaders(bool performance, bool request_fp16, bool request_lsfg4, bool enabled);
    void update_display_rate(bool enabled, bool output_120hz);
    uint32_t generate(bool new_frame);
    // for the performance overlay and SaltyNX
    void count_generated();
};

} // namespace renderer::deko3d
