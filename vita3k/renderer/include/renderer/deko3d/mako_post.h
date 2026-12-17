// SPDX-License-Identifier: GPL-3.0-or-later
//
// Open MAKO Spatial Scaler (GPL-3.0-or-later) and SMAA 1x HIGH (MIT) compute
// post-processing for Deko3D / Drako3D. Completely independent of Lossless.dll.

#pragma once

#include <renderer/deko3d/shader_cache.h>
#include <renderer/deko3d/surface_cache.h>
#include <renderer/deko3d/types.h>

#include <cstdint>

namespace renderer::deko3d {

struct DKState;

class MakoPostProcessor {
public:
    explicit MakoPostProcessor(DKState &state)
        : state(state) {}

    // Runs optional MAKO SMAA 1x (in-place at source texture resolution) followed by optional
    // MAKO Spatial Scaler (at out_width x out_height). Updates `slot` and `viewport` whenever a
    // pass runs. Returns true iff the MAKO Spatial Scaler produced the final output image (in
    // which case the caller should present `slot` 1:1 with nearest filtering and skip other filters).
    bool apply(bool enable_smaa, bool enable_scaler, float sharpness,
        uint32_t out_width, uint32_t out_height, uint32_t &slot, Viewport &viewport);

    // The GPU must be idle when called.
    void cleanup();

private:
    struct RwImage {
        Image image;
        uint32_t storage_slot = BLANK_IMAGE_SLOT;
    };

    DKState &state;

    Shader scale_shader;
    Shader smaa_edges_shader;
    Shader smaa_weights_shader;
    Shader smaa_blend_shader;
    bool scale_shader_attempted = false;
    bool smaa_shaders_attempted = false;
    bool scale_shader_ok = false;
    bool smaa_shaders_ok = false;

    Image smaa_area;
    Image smaa_search;
    bool smaa_luts_attempted = false;
    bool smaa_luts_ok = false;

    RwImage smaa_edges;
    RwImage smaa_weights;
    RwImage smaa_output;
    RwImage scale_output;

    bool ensure_scale_shader();
    bool ensure_smaa_shaders();
    bool ensure_smaa_luts(bool &descriptors_dirty);
    bool ensure_rw_image(RwImage &target, uint32_t width, uint32_t height, bool &descriptors_dirty);
    void release_rw_deferred(RwImage &target);
    void free_rw_immediate(RwImage &target);
    void free_image_immediate(Image &image);
};

} // namespace renderer::deko3d
