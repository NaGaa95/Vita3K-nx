// SPDX-License-Identifier: GPL-3.0-or-later
//
// Shared thread-safe runtime configuration for Switch / Switch 2 LSFG backends
// (Deko3D, Drako3D, and Vulkan). Any thread may update or read options without
// touching backend-specific headers or pre-existing renderer creation calls.

#pragma once

#include <renderer/SwitchLSFGScheduler.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string_view>

namespace renderer::lsfg_config {

struct RuntimeOptions {
    SwitchLSFGMode mode = SwitchLSFGMode::Adaptive;
    uint32_t multiplier = 2; // 2..4
    uint32_t target_fps = 0; // 0 = auto display refresh, else 60 (or 60/90/120 on Switch 2)
#ifdef __SWITCH2__
    float flow_scale = 0.5f;
#else
    float flow_scale = 0.25f;
#endif
    bool performance_mode = true;
    bool lsfg4 = false; // LSFG 4 if Lossless.dll has it, else LSFG 3.1
    bool output_120hz = false; // Switch 2 only
    bool use_fp16 = false;     // Switch 2 only (forced false on Switch 1)
    uint32_t generation = 0;
};

namespace detail {
inline std::atomic<uint8_t> mode{ static_cast<uint8_t>(SwitchLSFGMode::Adaptive) };
inline std::atomic<uint32_t> multiplier{ 2 };
inline std::atomic<uint32_t> target_fps{ 0 };
#ifdef __SWITCH2__
inline std::atomic<float> flow_scale{ 0.5f };
#else
inline std::atomic<float> flow_scale{ 0.25f };
#endif
inline std::atomic<bool> performance_mode{ true };
inline std::atomic<bool> lsfg4{ false };
inline std::atomic<bool> output_120hz{ false };
inline std::atomic<bool> use_fp16{ false };
inline std::atomic<uint32_t> generation{ 0 };
inline std::atomic<bool> configured{ false };
} // namespace detail

inline float clamp_flow_scale(float v) {
    return v >= 1.0f ? 1.0f : v >= 0.5f ? 0.5f
                                        : 0.25f;
}

inline SwitchLSFGMode parse_mode(std::string_view mode_str) {
    return mode_str == "fixed" ? SwitchLSFGMode::Fixed : SwitchLSFGMode::Adaptive;
}

inline const char *mode_name(SwitchLSFGMode mode) {
    return mode == SwitchLSFGMode::Fixed ? "fixed" : "adaptive";
}

inline void set_options(SwitchLSFGMode mode, int multiplier, int target_fps,
    float flow_scale, bool performance_mode, bool output_120hz, bool use_fp16, bool lsfg4) {
    detail::mode.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
    detail::multiplier.store(static_cast<uint32_t>(std::clamp(multiplier, 2, 4)), std::memory_order_relaxed);
    detail::flow_scale.store(clamp_flow_scale(flow_scale), std::memory_order_relaxed);
    detail::performance_mode.store(performance_mode, std::memory_order_relaxed);
    detail::lsfg4.store(lsfg4, std::memory_order_relaxed);
#ifdef __SWITCH2__
    const uint32_t clamped_target = target_fps <= 0 ? 0u : static_cast<uint32_t>(std::clamp(target_fps, 40, 120));
    detail::target_fps.store(clamped_target, std::memory_order_relaxed);
    detail::output_120hz.store(output_120hz, std::memory_order_relaxed);
    detail::use_fp16.store(use_fp16, std::memory_order_relaxed);
#else
    (void)output_120hz;
    (void)use_fp16;
    const uint32_t clamped_target = target_fps <= 0 ? 0u : static_cast<uint32_t>(std::clamp(target_fps, 40, 60));
    detail::target_fps.store(clamped_target, std::memory_order_relaxed);
    detail::output_120hz.store(false, std::memory_order_relaxed);
    detail::use_fp16.store(false, std::memory_order_relaxed);
#endif
    detail::configured.store(true, std::memory_order_release);
    detail::generation.fetch_add(1u, std::memory_order_release);
}

template <typename CurrentConfig>
inline void set_from_config(const CurrentConfig &cc) {
    set_options(parse_mode(cc.switch_lsfg_mode), cc.switch_lsfg_multiplier, cc.switch_lsfg_target_fps,
        cc.switch_lsfg_flow_scale, cc.switch_lsfg_performance, cc.switch_lsfg_120hz, cc.switch_lsfg_fp16,
        cc.switch_lsfg_model == "4");
}

inline RuntimeOptions get_options() {
    RuntimeOptions opts;
    opts.generation = detail::generation.load(std::memory_order_acquire);
    opts.mode = static_cast<SwitchLSFGMode>(detail::mode.load(std::memory_order_relaxed));
    opts.multiplier = detail::multiplier.load(std::memory_order_relaxed);
    opts.target_fps = detail::target_fps.load(std::memory_order_relaxed);
    opts.flow_scale = detail::flow_scale.load(std::memory_order_relaxed);
    opts.performance_mode = detail::performance_mode.load(std::memory_order_relaxed);
    opts.lsfg4 = detail::lsfg4.load(std::memory_order_relaxed);
    opts.output_120hz = detail::output_120hz.load(std::memory_order_relaxed);
#ifdef __SWITCH2__
    opts.use_fp16 = detail::use_fp16.load(std::memory_order_relaxed);
#else
    opts.use_fp16 = false;
#endif
    return opts;
}

inline bool is_configured() {
    return detail::configured.load(std::memory_order_acquire);
}

} // namespace renderer::lsfg_config
