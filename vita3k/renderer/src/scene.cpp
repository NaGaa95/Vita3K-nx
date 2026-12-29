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

#include <memory>

#include <gxm/types.h>
#include <renderer/color_store.h>
#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/functions.h>
#include <renderer/state.h>
#include <renderer/surface_tracking.h>
#include <renderer/types.h>

#include <renderer/gl/functions.h>
#include <renderer/gl/types.h>

#include <renderer/vulkan/functions.h>
#ifdef __SWITCH__
#include <renderer/deko3d/functions.h>
#endif
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>

#include <config/state.h>
#include <util/align.h>
#include <util/log.h>
#include <util/tracy.h>

#include <cstring>

#define DEBUG_FRAMEBUFFER 1

#if DEBUG_FRAMEBUFFER
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#endif

namespace renderer {
template <typename T>
static T get_command_data(const Command &command, const std::size_t offset) {
    T value;
    std::memcpy(&value, command.data + offset, sizeof(value));
    return value;
}

template <typename T>
static void set_command_data(Command &command, const std::size_t offset, const T value) {
    std::memcpy(command.data + offset, &value, sizeof(value));
}

static Command *copy_command(Context &destination, const Command &source) {
    Command *copy = destination.alloc_func();
    const auto allocation_flags = copy->flags;

    copy->opcode = source.opcode;
    copy->flags = allocation_flags;
    std::memcpy(copy->data, source.data, sizeof(copy->data));
    copy->status = source.status;
    copy->next = nullptr;

    if (source.opcode == CommandOpcode::SetContext) {
        constexpr std::size_t color_offset = sizeof(RenderTarget *);
        constexpr std::size_t depth_offset = color_offset + sizeof(SceGxmColorSurface *);
        const auto *color_surface = get_command_data<SceGxmColorSurface *>(source, color_offset);
        const auto *depth_stencil_surface = get_command_data<SceGxmDepthStencilSurface *>(source, depth_offset);
        auto *color_surface_copy = color_surface ? new SceGxmColorSurface(*color_surface) : nullptr;
        auto *depth_stencil_surface_copy = depth_stencil_surface ? new SceGxmDepthStencilSurface(*depth_stencil_surface) : nullptr;
        set_command_data(*copy, color_offset, color_surface_copy);
        set_command_data(*copy, depth_offset, depth_stencil_surface_copy);
    }

    return copy;
}

void append_command_list(Context &destination, const CommandList &source) {
    Command *first_copy = nullptr;
    Command *last_copy = nullptr;
    for (const Command *command = source.first; command; command = command->next) {
        Command *copy = copy_command(destination, *command);
        if (last_copy)
            last_copy->next = copy;
        else
            first_copy = copy;
        last_copy = copy;

        if (command == source.last)
            break;
    }

    if (!first_copy)
        return;

    if (destination.command_list.last)
        destination.command_list.last->next = first_copy;
    else
        destination.command_list.first = first_copy;
    destination.command_list.last = last_copy;
}

template <typename T>
static T read_payload(const Command &cmd, const size_t offset) {
    T value;
    memcpy(&value, cmd.data + offset, sizeof(T));
    return value;
}

void destroy_command_payload(Command &cmd) {
    switch (cmd.opcode) {
    case CommandOpcode::SetContext: {
        delete read_payload<SceGxmColorSurface *>(cmd, sizeof(RenderTarget *));
        delete read_payload<SceGxmDepthStencilSurface *>(cmd, sizeof(RenderTarget *) + sizeof(SceGxmColorSurface *));
        delete read_payload<SceGxmDepthStencilSurface *>(cmd, sizeof(RenderTarget *) + sizeof(SceGxmColorSurface *) + sizeof(SceGxmDepthStencilSurface *));
        break;
    }

    case CommandOpcode::SetScreenFilter:
        delete read_payload<std::string *>(cmd, 0);
        break;

    case CommandOpcode::TransferCopy:
        delete[] read_payload<SceGxmTransferImage *>(cmd, 2 * sizeof(uint32_t) + sizeof(SceGxmTransferColorKeyMode));
        break;

    case CommandOpcode::TransferDownscale:
        delete read_payload<SceGxmTransferImage *>(cmd, 0);
        delete read_payload<SceGxmTransferImage *>(cmd, sizeof(SceGxmTransferImage *));
        break;

    case CommandOpcode::TransferFill:
        delete read_payload<SceGxmTransferImage *>(cmd, sizeof(uint32_t));
        break;

    default:
        break;
    }
}

// The pixels of the render target that a scene can draw to
static std::pair<uint32_t, uint32_t> get_pixels(const Context &context) {
    return { context.valid_region.xMax + 1, context.valid_region.yMax + 1 };
}

std::pair<uint32_t, uint32_t> Context::get_drawn_size() const {
    const auto [width, height] = get_pixels(*this);
    const uint32_t factor = current_render_target->multisample_mode && !record.color_surface.downscale ? 2 : 1;
    return { width * factor, height * factor };
}

// The samples of these pixels
static std::pair<uint32_t, uint32_t> get_samples(const Context &context) {
    const SceGxmMultisampleMode multisample_mode = context.current_render_target->multisample_mode;
    const auto [width, height] = get_pixels(context);
    return { width * (multisample_mode == SCE_GXM_MULTISAMPLE_4X ? 2 : 1), height * (multisample_mode == SCE_GXM_MULTISAMPLE_NONE ? 1 : 2) };
}

// The part of the surface a scene can draw to
static SurfaceDesc describe_drawn_surface(const SceGxmColorSurface &color_surface, const Context &context) {
    SurfaceDesc surface = describe_color_surface(color_surface);
    // It has a pixel for each sample unless it is downscaled
    const auto [drawn_width, drawn_height] = color_surface.downscale ? get_pixels(context) : get_samples(context);
    const uint32_t width = std::min(surface.width, drawn_width);
    const uint32_t height = std::min(surface.height, drawn_height);
    if (surface.layout != layout::Type::Swizzled) {
        surface.width = width;
        surface.height = height;
    } else if (width < surface.width || height < surface.height) {
        surface.drawn_width = width;
        surface.drawn_height = height;
    }
    return surface;
}

COMMAND(handle_set_context) {
    TRACY_FUNC_COMMANDS(handle_set_context);
    RenderTarget *rt = helper.pop<RenderTarget *>();
    const SceGxmColorSurface *color_surface = helper.pop<SceGxmColorSurface *>();
    const SceGxmDepthStencilSurface *depth_stencil_surface = helper.pop<SceGxmDepthStencilSurface *>();
    const SceGxmDepthStencilSurface *load_surface = helper.pop<SceGxmDepthStencilSurface *>();

    render_context->current_render_target = rt;
    // It is made of whole tiles
    const SceGxmValidRegion region = helper.pop<SceGxmValidRegion>();
    render_context->valid_region.xMax = std::min<uint32_t>(region.xMax | (layout::TILE_SIZE - 1), rt->guest_width - 1);
    render_context->valid_region.yMax = std::min<uint32_t>(region.yMax | (layout::TILE_SIZE - 1), rt->guest_height - 1);

    if (color_surface && !color_surface->disabled) {
        render_context->record.color_surface = *color_surface;
        // A colour surface of zero size has nothing to draw into: the scene is
        // drawn without it (Zero Time Dilemma).
        if (color_surface->data && (color_surface->width == 0 || color_surface->height == 0)) {
            static uint32_t zero_size_surfaces = 0;
            if (++zero_size_surfaces <= 8 || zero_size_surfaces % 1000 == 0)
                LOG_WARN("Colour surface at 0x{:X} is {}x{} (format 0x{:X}); scene drawn without it ({} so far)",
                    color_surface->data.address(), color_surface->width, color_surface->height,
                    static_cast<uint32_t>(color_surface->colorFormat), zero_size_surfaces);
            render_context->record.color_surface.data = nullptr;
            render_context->record.color_surface.colorFormat = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
            render_context->record.color_surface.downscale = false;
        }
    } else {
        render_context->record.color_surface.data = nullptr;
        // The one of the image that is drawn to instead
        render_context->record.color_surface.colorFormat = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
        render_context->record.color_surface.downscale = false;
    }

    if (renderer.tracks_surfaces) {
        std::optional<SurfaceDesc> drawn;
        if (render_context->record.color_surface.data) {
            const SurfaceDesc surface = describe_color_surface(render_context->record.color_surface);
            // A new image is loaded from memory, so the last scenes there have to be stored first
            if (renderer.surface_writes.loads_new_image(surface))
                store_skipped_surfaces(renderer, mem, surface.address, surface.end());
            drawn = describe_drawn_surface(render_context->record.color_surface, *render_context);
            store_overwritten_surfaces(renderer, mem, *drawn);
        }
        renderer.surface_writes.next_scene(drawn);
    }

    render_context->scene_has_draws = false;
    render_context->stored_samples = {};
    render_context->loaded_samples = {};
    // The host image of a multisampled surface doesn't have all of its samples
    bool can_store = rt->multisample_mode == SCE_GXM_MULTISAMPLE_NONE;
    const bool has_memory = can_store && !renderer.disable_surface_sync;
    // For depth and for stencil
    std::array<bool, 2> in_memory{ has_memory && renderer.can_store_samples(true), has_memory && renderer.can_store_samples(false) };
    const bool force_store = depth_stencil_surface && !depth_stencil_surface->disabled() && depth_stencil_surface->force_store;
    const SurfaceWrites &writes = renderer.surface_writes;
    const bool loads_image = load_surface && load_surface->force_load
        && !(in_memory[load_surface->depth_data ? 0 : 1] && writes.has_samples_in_memory(load_surface->depth_data.address(), SamplesKind::Depth) && writes.has_samples_in_memory(load_surface->stencil_data.address(), SamplesKind::Stencil));
    if (!load_surface) {
        load_surface = depth_stencil_surface;
    } else if (loads_image) {
        // Only the image of the load surface has its samples, so draw to that one. Its memory stays as it is.
        depth_stencil_surface = load_surface;
        can_store = false;
        in_memory = {};
    }
    if (depth_stencil_surface && !depth_stencil_surface->disabled()) {
        SceGxmDepthStencilSurface &record = render_context->record.depth_stencil_surface;
        record = *depth_stencil_surface;
        record.background_depth = load_surface->background_depth;
        record.stencil = load_surface->stencil;
        record.mask = load_surface->mask;
        record.force_store = force_store;
        if (renderer.tracks_surfaces) {
            const auto [width, height] = get_samples(*render_context);
            const bool stores = force_store && can_store;
            const DepthStencilDesc drawn{ describe_depth(record, width, height), describe_stencil(record, width, height) };
            for (size_t i = 0; i < drawn.size(); i++) {
                const std::optional<SurfaceDesc> &surface = drawn[i];
                if (!surface)
                    continue;
                if (stores && renderer.can_store_samples(surface->has_depth())) {
                    store_overwritten_surfaces(renderer, mem, *surface);
                    render_context->stored_samples[i] = surface;
                } else {
                    store_skipped_samples(renderer, mem, surface->address);
                }
            }
            DepthStencilDesc loaded{};
            if (load_surface->force_load)
                loaded = { describe_depth(*load_surface, width, height), describe_stencil(*load_surface, width, height) };
            const SamplesStart start = renderer.surface_writes.begin_samples(renderer, mem, loaded, drawn, force_store, in_memory);
            render_context->loaded_samples = loaded;
            if (start == SamplesStart::Memory) {
                for (const std::optional<SurfaceDesc> &surface : loaded) {
                    if (surface)
                        finish_writes_to(renderer, mem, surface->address, surface->end());
                }
            }
            record.force_load = start != SamplesStart::Background;
        } else {
            record.force_load = load_surface->force_load;
        }
    } else {
        render_context->record.depth_stencil_surface = {};
        render_context->record.depth_stencil_surface.background_depth = 1.0f;
        render_context->record.depth_stencil_surface.mask = 1;
        render_context->record.depth_stencil_surface.unk2 = 1;
    }

    destroy_command_payload(*helper.cmd);

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        gl::set_context(dynamic_cast<gl::GLState &>(renderer), *reinterpret_cast<gl::GLContext *>(render_context), mem, reinterpret_cast<const gl::GLRenderTarget *>(rt), features);
        break;

    case Backend::Vulkan:
        vulkan::set_context(*reinterpret_cast<vulkan::VKContext *>(render_context), mem, reinterpret_cast<vulkan::VKRenderTarget *>(rt), features);
        break;

#ifdef __SWITCH__
    case Backend::Deko3D:
        deko3d::set_context(*static_cast<deko3d::DKContext *>(render_context), mem, static_cast<deko3d::DKRenderTarget *>(rt), features);
        break;
#endif

    default:
        REPORT_MISSING(renderer.current_backend);
        break;
    }
}

void signal_notifications(State &state, MemState &mem, const SceGxmNotification &vertex_notification, const SceGxmNotification &fragment_notification) {
    if (!vertex_notification.address && !fragment_notification.address)
        return;

    std::unique_lock<std::mutex> lock(state.notification_mutex);

    if (vertex_notification.address)
        *vertex_notification.address.get(mem) = vertex_notification.value;
    if (fragment_notification.address)
        *fragment_notification.address.get(mem) = fragment_notification.value;

    // unlocking before a notify should be faster
    lock.unlock();
    state.notification_ready.notify_all();
    signal_gpu_event();
}

// Queues the notifications of a scene, after what the game reads once they are signaled
static void queue_scene_signals(State &state, const SceGxmNotification &vertex_notification, const SceGxmNotification &fragment_notification) {
    if (vertex_notification.address || fragment_notification.address)
        state.completions.push(NotificationSignal{ vertex_notification, fragment_notification });
    for (CompletionWork &work : state.late_work)
        state.completions.push(std::move(work));
    state.late_work.clear();
}

COMMAND(handle_sync_surface_data) {
    TRACY_FUNC_COMMANDS(handle_sync_surface_data);

    const SceGxmNotification vertex_notification = helper.pop<SceGxmNotification>();
    const SceGxmNotification fragment_notification = helper.pop<SceGxmNotification>();
    // The scene leaves the rest of the memory as it was
    const SurfaceDesc surface = describe_drawn_surface(render_context->record.color_surface, *render_context);

    const bool store = surface.address && renderer.cpu_read_watch.should_store(renderer, mem, surface);
    // The store writes to the pages it shares with other surfaces
    if (store)
        store_skipped_surfaces(renderer, mem, surface.address, surface.end());
    renderer.end_scene(*render_context, mem, surface, store, renderer.disable_surface_sync);

    // Without draws the scene leaves the depth and stencil as they were
    if (!render_context->scene_has_draws)
        render_context->stored_samples = {};
    renderer.surface_writes.end_samples(render_context->scene_has_draws);
    for (const std::optional<SurfaceDesc> &samples : render_context->stored_samples) {
        if (!samples)
            continue;
        const bool store_samples = renderer.cpu_read_watch.should_store(renderer, mem, *samples);
        if (store_samples) {
            store_skipped_surfaces(renderer, mem, samples->address, samples->end());
            renderer.store_surface(*samples);
        }
        // A skipped store is done before anything uses the memory
        if (store_samples || !renderer.disable_surface_sync)
            renderer.surface_writes.mark_samples_stored(*samples);
    }

#if DEBUG_FRAMEBUFFER
    // Before the notification, the game can use the memory for something else after it
    if (store && config.color_surface_debug && surface.bytes_per_pixel() == 4) {
        renderer.completions.push(HostWork{ [&mem, surface]() {
            const std::string filename = fmt::format("color_surface_0x{:X}.png", surface.address);

            const layout::Image image{ surface.layout, surface.width, surface.height, surface.stride, 4 };
            const uint32_t row_bytes = surface.width * 4;
            std::vector<uint8_t> pixels(static_cast<size_t>(row_bytes) * surface.height);
            layout::to_linear(image, Ptr<uint8_t>(surface.address).get(mem), pixels.data(), row_bytes, { 0, 0, surface.width, surface.height });

            // Assuming output is RGBA
            const int result = stbi_write_png(filename.c_str(), surface.width, surface.height, 4, pixels.data(), row_bytes);

            if (!result) {
                LOG_TRACE("Fail to save color surface 0x{:X}", surface.address);
            }
        } });
    }
#endif

    queue_scene_signals(renderer, vertex_notification, fragment_notification);
    renderer.completions.run(renderer, mem, false);
}

COMMAND(handle_mid_scene_flush) {
    TRACY_FUNC_COMMANDS(handle_mid_scene_flush);

    if (!renderer.features.enable_memory_mapping) {
        // handle it like a simple notification
        cmd_handle_notification(renderer, mem, config, helper, features, render_context);
        return;
    }

    const SceGxmNotification notification = helper.pop<SceGxmNotification>();
    if (renderer.current_backend == Backend::Vulkan)
        vulkan::mid_scene_flush(*reinterpret_cast<vulkan::VKContext *>(render_context), notification);
#ifdef __SWITCH__
    else if (renderer.current_backend == Backend::Deko3D)
        deko3d::mid_scene_flush(*static_cast<deko3d::DKContext *>(render_context), notification);
#endif
    queue_scene_signals(renderer, notification, {});
}

COMMAND(handle_draw) {
    TRACY_FUNC_COMMANDS(handle_draw);
    SceGxmPrimitiveType type = helper.pop<SceGxmPrimitiveType>();
    SceGxmIndexFormat format = helper.pop<SceGxmIndexFormat>();
    Ptr<const void> indices = helper.pop<Ptr<const void>>();
    const std::uint32_t count = helper.pop<const std::uint32_t>();
    const std::uint32_t instance_count = helper.pop<const std::uint32_t>();
    const std::int32_t base_vertex = helper.pop<const std::int32_t>();

    if (may_have_unfinished_writes(renderer)) {
        const uint32_t index_bytes = count * (format == SCE_GXM_INDEX_FORMAT_U16 ? 2 : 4);
        finish_writes_to(renderer, mem, indices.address(), indices.address() + index_bytes);
        for (const GXMStreamInfo &stream : render_context->record.vertex_streams) {
            // With memory mapping the size is not known, only the first vertex is looked at
            if (stream.data)
                finish_writes_to(renderer, mem, stream.data.address(), stream.data.address() + std::max<uint32_t>(static_cast<uint32_t>(stream.size), 1));
        }
    }

    if (!render_context->scene_has_draws) {
        render_context->scene_has_draws = true;
        // Without downscale the image has all samples, so it is read as one without multisampling
        const bool downscaled = render_context->record.color_surface.downscale;
        renderer.surface_writes.begin_draws(mem, downscaled ? render_context->current_render_target->multisample_mode : SCE_GXM_MULTISAMPLE_NONE);
        // A scene without draws leaves the image as it is, and what the draw reads can still come from it
        if (renderer.surface_writes.loads_samples()) {
            const DepthStencilDesc &loaded = render_context->loaded_samples;
            // A transfer after the start of the scene can still be queued
            for (const std::optional<SurfaceDesc> &surface : loaded) {
                if (surface)
                    finish_writes_to(renderer, mem, surface->address, surface->end());
            }
            renderer.load_samples(mem, loaded, render_context->record.depth_stencil_surface);
        }
    }

    // Without a color surface the fragment color is never written to memory. It can only matter if
    // a later draw of the scene reads it back and uses it to discard, to replace the depth or to
    // store to guest memory. Until a render target shows such a draw, skip the color output of its
    // color-less scenes: this lets the host GPU drop the fragment shader of depth only passes altogether.
    // The commands of a scene can be submitted in several parts, so the first reader is only seen
    // when it is drawn: the draws before it in that one scene keep their color skipped.
    GxmRecordState &record = render_context->record;
    RenderTarget *target = render_context->current_render_target;
    const bool has_color_surface = static_cast<bool>(record.color_surface.data);

    // A mask update writes 0 under the NEVER stencil function and 1 under ALWAYS. The value
    // is taken here, from the stencil function in force at the draw: stencil state reaches
    // the renderer only when it changes, and at a scene's start before the fragment program,
    // so a value worked out when the state arrived could be the previous one. vitaGL's
    // scissor sets the same ALWAYS each frame; its mask updates all wrote 0 and every later
    // draw was rejected (Super Hexagon: a black picture since mask updates write).
    if (const SceGxmFragmentProgram *fragment = record.fragment_program.get(mem); fragment && fragment->is_maskupdate)
        record.writing_mask = record.front_stencil_state_op.func == SCE_GXM_STENCIL_FUNC_NEVER ? 0.0f : 1.0f;
    if (!has_color_surface && target && !target->color_observed_without_surface) {
        const SceGxmProgram &fragment_program = *record.fragment_program.get(mem)->program.get(mem);
        const bool stores_to_memory = (fragment_program.program_flags & SCE_GXM_PROGRAM_FLAG_BUFFER_STORE) != 0;
        if (fragment_program.is_frag_color_used() && (fragment_program.is_discard_used() || fragment_program.is_depth_replace_used() || stores_to_memory)) {
            LOG_INFO_ONCE("A scene without color surface reads back the fragment color, keeping its color output");
            target->color_observed_without_surface = true;
        }
    }
    const bool skip_color_output = !has_color_surface && !record.is_maskupdate && !(target && target->color_observed_without_surface);
    if (record.skip_color_output != skip_color_output) {
        record.skip_color_output = skip_color_output;
        if (renderer.current_backend == Backend::Vulkan)
            vulkan::refresh_pipeline(*reinterpret_cast<vulkan::VKContext *>(render_context));
#ifdef __SWITCH__
        if (renderer.current_backend == Backend::Deko3D)
            deko3d::refresh_pipeline(*static_cast<deko3d::DKContext *>(render_context));
#endif
    }

    switch (renderer.current_backend) {
    case Backend::OpenGL:
        gl::draw(dynamic_cast<gl::GLState &>(renderer), *reinterpret_cast<gl::GLContext *>(render_context),
            features, type, format, indices.cast<void>().get(mem), count, instance_count, mem, config, base_vertex);
        break;

    case Backend::Vulkan:
        vulkan::draw(*reinterpret_cast<vulkan::VKContext *>(render_context), type, format, indices.cast<void>(),
            count, instance_count, mem, config, base_vertex);
        break;

#ifdef __SWITCH__
    case Backend::Deko3D:
        deko3d::draw(*static_cast<deko3d::DKContext *>(render_context), type, format, indices.cast<void>(),
            count, instance_count, mem, config, base_vertex);
        break;
#endif

    default:
        REPORT_MISSING(renderer.current_backend);
        break;
    }
}
} // namespace renderer
