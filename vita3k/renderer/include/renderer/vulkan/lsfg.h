// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Vita3K consistently uses Vulkan-Hpp as aggregate C-style structures so its
// designated initializers remain valid. This header can be the first Vulkan
// include in Switch-only translation units, so establish the same mode here.
#ifndef VULKAN_HPP_NO_CONSTRUCTORS
#define VULKAN_HPP_NO_CONSTRUCTORS
#endif
// As vkutil.h: the structs' operator<=> compares handles through an implicit
// conversion Vulkan-Hpp only provides where pointers are 64-bit.
#ifndef VULKAN_HPP_NO_SPACESHIP_OPERATOR
#define VULKAN_HPP_NO_SPACESHIP_OPERATOR
#endif
#include <vulkan/vulkan.hpp>

#include <string>
#include <vector>

namespace renderer::vulkan {

struct VKState;

namespace lsfg {

// Lossless Scaling ships these shaders separately. Vita3K never bundles the
// proprietary DLL; users provide it (renderer/lsfg_file.h says where).

// output_120hz: allow the docked 120 Hz mode for 50/60 FPS games.
// Ready when prepare (frame generation on in Settings, for every game or for this one, with
// Lossless.dll on the card), and on from the start when start_on (turned on for this game with the
// quick menu's button).
void begin_session(bool prepare, bool start_on, float flow_scale, bool performance_mode, bool output_120hz);
void end_session();

bool is_session_prepared();
void disable_session(const char *reason);

// Swapchain handles remain owned by Vita3K.
bool register_swapchain(VKState &state, vk::SwapchainKHR swapchain,
    vk::Extent2D extent, const std::vector<vk::Image> &images);
void unregister_swapchain();

vk::Result present(VKState &state, const vk::PresentInfoKHR &present_info);

bool is_dll_installed();
bool is_available();
bool is_enabled();
bool is_high_rate_passthrough();
bool request_enabled(bool enabled);
std::string get_status();

} // namespace lsfg
} // namespace renderer::vulkan
