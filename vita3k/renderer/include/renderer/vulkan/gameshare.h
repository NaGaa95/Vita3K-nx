// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace renderer {
struct State;
}

namespace renderer::vulkan {

// GameShare's guest screen (Switch 2): a second swapchain on window (an NWindow*) that gets every
// presented frame scaled, overlays included. False when it cannot be made.
bool open_gameshare_screen(renderer::State &state, void *window);
void close_gameshare_screen(renderer::State &state);

} // namespace renderer::vulkan
