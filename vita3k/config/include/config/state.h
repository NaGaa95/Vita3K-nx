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

#include <config/config.h>

#include <util/fs.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// The frontend that runs the emulator
enum class Frontend {
    // The full Qt interface
    qt,
    // A plain SDL window that runs the app given on the command line and quits with it
    sdl,
};

// Configuration File options
struct Config {
    // Optional config settings
    std::optional<fs::path> content_path;
    std::optional<std::string> run_app_path;
    std::optional<std::string> recompile_shader_path;
    std::optional<std::string> delete_title_id;
    std::optional<std::string> pkg_path;
    std::optional<std::string> pkg_zrif;
    std::optional<std::string> pup_path;
    std::optional<bool> system_music;

    // Setting not present in the YAML file
    fs::path config_path = {};
    std::string app_args;
    std::string launch_uri;
    std::string self_path;
    bool overwrite_config = true;
    bool load_config = false;
    bool fullscreen = false;
    bool console = false;
    bool load_app_list = false;
    Frontend frontend = Frontend::qt;

    fs::path get_vita_fs_path() const {
        return fs_utils::utf8_to_path(vita_fs_path);
    }

    void set_vita_fs_path(const fs::path &new_vita_fs_path) {
        vita_fs_path = fs_utils::path_to_utf8(new_vita_fs_path);
    }

    /**
     * @brief Config struct for per-app configurable settings
     *
     * All the settings that appear in this struct can be adjusted using app-specific custom config files.
     */
    struct CurrentConfig {
        bool cpu_opt = true;
        bool accurate_thread_scheduling = false;
        bool preempt_on_wake = false;
        int preempt_on_wake_us = 1000;
        int guest_cores = 3;
        bool switch_lsfg_enabled = false;
        std::string switch_lsfg_mode = "adaptive";
        std::string switch_lsfg_model = "3"; // "3" (LSFG 3.1) or "4" (LSFG 4, when Lossless.dll has it)
        int switch_lsfg_multiplier = 2;
        int switch_lsfg_target_fps = 0;
        float switch_lsfg_flow_scale = VITA3K_DEFAULT_LSFG_FLOW_SCALE;
        bool switch_lsfg_performance = true;
        bool switch_lsfg_fp16 = false;
        bool switch_lsfg_120hz = false;
        bool switch_mako_scaler = false;
        int switch_mako_sharpness = 50;
        bool switch_mako_smaa = false;
        int modules_mode = ModulesMode::AUTOMATIC;
        std::vector<std::string> lle_modules = {};
        std::string audio_backend = "SDL";
        int audio_volume = 100;
        bool ngs_enable = true;
        bool ngs_hw_mixer = true;
        bool pstv_mode = false;
        std::string backend_renderer = VITA3K_DEFAULT_RENDERER;
        int gpu_idx = 0;
#ifdef __ANDROID__
        std::string custom_driver_name{};
#endif
        bool high_accuracy = false;
        bool force_full_precision = false;
        float resolution_multiplier = 1.0f;
        // The Switch docked (resolution_multiplier is handheld): 4/3, 1280 x 725, the TV's 720p.
        float docked_resolution_multiplier = 1.3333334f;
        bool disable_surface_sync = false;
        int surface_sync_max_pixels = 0;
        std::string screen_filter = "Bilinear";
        float fsr_sharpness = 0.8f;
        std::string memory_mapping = "double-buffer";
        bool v_sync = true;
        int anisotropic_filtering = 1;
        bool async_pipeline_compilation = true;
        bool import_textures = false;
        bool export_textures = false;
        bool export_as_png = false;
        int vblank_rate = 60;
        bool shader_cache = true;
        bool shader_prepare = true;
        bool spirv_shader = VITA3K_DEFAULT_SPIRV_SHADER;
        bool texture_cache = true;
        bool stretch_the_display_area = false;
        bool fullscreen_hd_res_pixel_perfect = false;
        int file_loading_delay = 0;
        bool psn_signed_in = false;
        bool netcheck_offline = false;
        // Switch buttons: A and B trade places, and L/R with ZL/ZR (a game whose
        // main triggers are L and R plays them on ZL/ZR).
        bool switch_swap_ab = false;
        bool switch_swap_shoulders = false;
        // The Vita's rear touchpad: "rear" (ZL, ZR and the stick clicks tap four
        // spots on it), "zl"/"zr" (the touchscreen is the rear pad while that
        // trigger is held), "screen" (the touchscreen is the rear pad all the time),
        // "stick" (while ZL is held, a finger on the rear pad that the right stick
        // drags: for docked play), "custom".
        std::string switch_rear_touchpad = "rear";
        int sys_button = static_cast<int>(SCE_SYSTEM_PARAM_ENTER_BUTTON_CROSS);
        int sys_lang = static_cast<int>(SCE_SYSTEM_PARAM_LANG_ENGLISH_US);
        int sys_date_format = static_cast<int>(SCE_SYSTEM_PARAM_DATE_FORMAT_MMDDYYYY);
        int sys_time_format = static_cast<int>(SCE_SYSTEM_PARAM_TIME_FORMAT_12HOUR);
        std::vector<uint64_t> ime_langs = { 4 };
        bool log_active_shaders = false;
        bool log_uniforms = false;
        bool shader_debug_dump = false;
        bool color_surface_debug = false;
        bool validation_layer = true;
        bool disable_mask_bit = false;
        bool tracy_primitive_impl = false;
        std::vector<std::string> tracy_advanced_profiling_modules;
    };

    /**
     * @brief Config struct for per-app configurable settings
     *
     * All the settings that appear in this struct can be adjusted using app-specific custom config files.
     *
     * If no app-specific config file is loaded, the values of these settings will be exactly
     * the same values as the ones set on an app-agnostic level (global emulator settings). If an app-specific config
     * file is loaded, the values of these settings will match those of the loaded app-specific config file.
     */
    CurrentConfig current_config;

    Config() = default;
    Config(const Config &rhs) = delete;
    Config(Config &&rhs) = delete;

    Config &operator=(Config &&rhs) noexcept;
    Config &operator=(const Config &rhs) noexcept;

    // Generate members in the preprocessor with default values
#define CREATE_MEMBERS(option_type, option_name, option_default, member_name) \
    option_type member_name = option_default;

    CONFIG_LIST(CREATE_MEMBERS)
#undef CREATE_MEMBERS
};
