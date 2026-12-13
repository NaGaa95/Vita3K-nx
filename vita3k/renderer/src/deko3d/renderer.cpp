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

#include <renderer/deko3d/functions.h>
#include <renderer/deko3d/state.h>

#include <config/state.h>
#include <mem/functions.h>
#include <mem/state.h>
#include <shader/spirv_recompiler.h>
#include <util/align.h>
#include <util/log.h>

#include <switch.h>
#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif

namespace renderer::deko3d {

constexpr uint32_t QUEUE_COMMAND_MEMORY_SIZE = 1024 * 1024;
constexpr uint32_t IMAGE_BLOCK_SIZE = 16 * 1024 * 1024;

static void debug_callback(void *user_data, const char *context, DkResult result, const char *message) {
    LOG_ERROR("{}: {} (result {})", context ? context : "deko3d", message ? message : "", static_cast<int>(result));
}

bool create(std::unique_ptr<renderer::State> &state, const Config &config) {
    return dynamic_cast<DKState &>(*state).create(config);
}

DKState::DKState()
    : surface_cache(*this)
    , shader_cache(*this)
    , texture_cache(*this)
    , screen_renderer(*this) {
}

bool DKState::init() {
    shader_version = fmt::format("v{}", shader::CURRENT_VERSION);
    features.use_mask_bit = true;
    return true;
}

bool DKState::create(const Config &config) {
#ifdef __SWITCH2__
    // Mesa (the launcher, an earlier Vulkan session) has to give the GPU back first
    if (!nx2GpuReleaseForDrako3d())
        LOG_WARN("The GPU was not released for drako3d");
#endif

    DkDeviceMaker device_maker;
    dkDeviceMakerDefaults(&device_maker);
    device_maker.cbDebug = debug_callback;
#ifndef __SWITCH2__
    device_maker.cbAlloc = allocate_device_memory;
    device_maker.cbFree = free_device_memory;
#endif
    // Y points up in the clip space, unlike in the Vulkan shaders: the viewports flip it
    device_maker.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
    device = dkDeviceCreate(&device_maker);
    if (!device) {
        LOG_ERROR("Could not create the deko3d device");
        return false;
    }

    DkQueueMaker queue_maker;
    dkQueueMakerDefaults(&queue_maker, device);
    queue_maker.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio;
#ifdef __SWITCH2__
    // its culling data is not kept right when a shader writes the depth
    queue_maker.flags |= DkQueueFlags_DisableZcull;
#endif
    queue_maker.commandMemorySize = QUEUE_COMMAND_MEMORY_SIZE;
    queue_maker.flushThreshold = QUEUE_COMMAND_MEMORY_SIZE / 8;
    queue_maker.perWarpScratchMemorySize = PER_WARP_SCRATCH_SIZE;
    queue = dkQueueCreate(&queue_maker);
    if (!queue) {
        LOG_ERROR("Could not create the deko3d queue");
        return false;
    }

    DkCmdBufMaker cmd_maker;
    dkCmdBufMakerDefaults(&cmd_maker, device);
    cmd_maker.userData = this;
    cmd_maker.cbAddMem = add_command_memory_callback;
    cmd = dkCmdBufCreate(&cmd_maker);
    pre_cmd = dkCmdBufCreate(&cmd_maker);
    if (!cmd || !pre_cmd)
        return false;

    image_heap.init(device, IMAGE_BLOCK_SIZE, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
#ifdef VITA3K_IDENTITY_MEMORY
    has_guest_mirror = guest_mirror.init(device);
#endif

    // only for what cannot be read from imported guest memory
    bool created = rings[RING_VERTEX].create(device, 16 * 1024 * 1024, "vertex", 16);
    created = created && rings[RING_INDEX].create(device, 4 * 1024 * 1024, "index", 4);
    created = created && rings[RING_UNIFORM].create(device, 16 * 1024 * 1024, "uniform", DK_UNIFORM_BUF_ALIGNMENT);
    created = created && rings[RING_STAGING].create(device, 32 * 1024 * 1024, "texture upload", DK_IMAGE_LINEAR_STRIDE_ALIGNMENT);
    created = created && rings[RING_READBACK].create(device, 32 * 1024 * 1024, "readback", 64, true);
    for (size_t i = 0; i < rings.size(); i++) {
        rings[i].make_room = [this, i]() {
            if (collect_submissions(true))
                return true;
            if (!queue_usable())
                return false;
            // everything submitted is done: submit the list being recorded, if that frees something
            // RING_STAGING transfers are immediately recorded on pre_cmd and never deferred to prepare_draw.
            const uint64_t released = (draw_data_held && i != RING_STAGING) ? held_ring_heads[i] : rings[i].get_head();
            if (released <= rings[i].get_tail())
                return false;
            submit();
            return true;
        };
    }
    // freed by the wait thread
    rings[RING_READBACK].make_room = [this]() {
        Ring &ring = rings[RING_READBACK];
        const uint64_t tail = ring.get_tail();
        ring.release_until(readback_processed_head.load(std::memory_order_acquire));
        while (ring.get_tail() == tail && readback_requested_head > tail) {
            if (render_abort.load(std::memory_order_relaxed) || request_queue.is_aborted() || !queue_usable())
                return false;
            svcSleepThread(50'000);
            ring.release_until(readback_processed_head.load(std::memory_order_acquire));
        }
        return ring.get_tail() != tail;
    };

    constexpr uint32_t table_flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_ZeroFillInit;
    created = created && image_descriptors.create(device, IMAGE_DESCRIPTOR_COUNT * sizeof(DkImageDescriptor), table_flags);
    created = created && sampler_descriptors.create(device, SAMPLER_DESCRIPTOR_COUNT * sizeof(DkSamplerDescriptor), table_flags);
    if (!created)
        return false;

    free_image_slots.reserve(IMAGE_DESCRIPTOR_COUNT);
    for (uint32_t slot = IMAGE_DESCRIPTOR_COUNT - 1; slot > BLANK_IMAGE_SLOT; slot--)
        free_image_slots.push_back(slot);

    add_command_memory(pre_cmd, 0);
    begin_commands();

    if (!create_image(blank_image, DkImageFormat_RGBA8_Unorm, 4, 4, DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine))
        return false;
    const DkImageView blank_view = blank_image.view();
    dkImageDescriptorInitialize(reinterpret_cast<DkImageDescriptor *>(image_descriptors.cpu) + BLANK_IMAGE_SLOT, &blank_view, false, false);
    dkCmdBufBindRenderTarget(cmd, &blank_view, nullptr);
    const DkScissor blank_scissor{ 0, 0, 4, 4 };
    dkCmdBufSetScissors(cmd, 0, &blank_scissor, 1);
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 0.0f);

    DkSampler default_sampler;
    dkSamplerDefaults(&default_sampler);
    write_sampler(DEFAULT_SAMPLER_SLOT, default_sampler);
    DkSampler clamp_sampler = default_sampler;
    clamp_sampler.wrapMode[0] = DkWrapMode_ClampToEdge;
    clamp_sampler.wrapMode[1] = DkWrapMode_ClampToEdge;
    write_sampler(NEAREST_SAMPLER_SLOT, clamp_sampler);
    clamp_sampler.minFilter = DkFilter_Linear;
    clamp_sampler.magFilter = DkFilter_Linear;
    write_sampler(LINEAR_SAMPLER_SLOT, clamp_sampler);

    // before the swapchain, which depends on it
    // Enabled for this game (inherits from global when the game has no custom settings)
    lsfg::begin_session(config.current_config.switch_lsfg_enabled,
        config.current_config.switch_lsfg_enabled, config.current_config.switch_lsfg_flow_scale,
        config.current_config.switch_lsfg_performance, config.current_config.switch_lsfg_120hz);
    if (!shader_cache.init() || !screen_renderer.create())
        return false;

    init_overlay_font_dirs();
    if (!overlay_renderer.init(*this))
        LOG_WARN("The overlays could not be set up: the quick menu and the dialogs are not drawn");

    features.direct_fragcolor = true;
    features.support_shader_interlock = false;
    features.support_texture_barrier = false;
    features.spirv_shader = false;
    features.support_unknown_format = false;
    features.preserve_f16_nan_as_u16 = false;
    features.support_rgb_attributes = true;
    features.support_scaled_attribute_formats = true;
    features.support_clip_distance = true;
    features.support_gxm_clip_planes = true;

#ifdef VITA3K_IDENTITY_MEMORY
    mapping_method = MappingMethod::DoubleBuffer;
#else
    mapping_method = MappingMethod::ExernalHost;
#endif
    supported_mapping_methods_mask = (1 << static_cast<int>(MappingMethod::Disabled)) | (1 << static_cast<int>(mapping_method));
    features.enable_memory_mapping = true;

    return init();
}

void DKState::late_init(const Config &cfg, const std::string_view game_id, MemState &mem) {
    this->mem = &mem;
    shader_debug_dump = cfg.current_config.shader_debug_dump;
    surface_sync_clamp_rt = cfg.surface_sync_clamp_rt;
    shader_cache.use_prepared_shaders = cfg.current_config.shader_prepare;

    // texture viewport is faster but not entirely accurate
    features.use_texture_viewport = !cfg.current_config.high_accuracy;
    features.force_full_precision = cfg.current_config.force_full_precision;
    features.saturate_f16 = cfg.current_config.force_full_precision;

#ifdef VITA3K_IDENTITY_MEMORY
    use_guest_mirror = has_guest_mirror && cfg.current_config.memory_mapping != "disabled" && cfg.switch_buffer_protection;
    const char *const guest_memory = use_guest_mirror ? "mirrored" : "copied";
#else
    // vertices are copied with any other setting
    import_guest_memory = cfg.current_config.memory_mapping == "external-host";
    const char *const guest_memory = import_guest_memory ? "imported" : "copied";
#endif

    LOG_WARN("Switch {} runtime: guest memory {}, async shader compilation={}, surface sync={}",
        get_gpu_name(), guest_memory,
        cfg.current_config.async_pipeline_compilation ? "enabled" : "disabled",
        cfg.current_config.disable_surface_sync ? "disabled" : "enabled");

#ifdef VITA3K_IDENTITY_MEMORY
    // write tracking (mem.cpp) sees every write to the pages of a large texture
    texture_cache.init(cfg.switch_texture_protection, texture_folder(), game_id);
    surface_cache.set_write_watch_enabled(cfg.switch_texture_protection);
#else
    // guest writes cannot be trapped, so textures are checked with a hash
    texture_cache.init(false, texture_folder(), game_id);
#endif
}

void DKState::set_app(const char *title_id, const char *self_name) {
    State::set_app(title_id, self_name);
    shader_cache.open_pack();
}

void DKState::cleanup() {
    if (queue)
        wait_idle();

    request_queue.abort();
    if (gpu_request_wait_thread.joinable())
        gpu_request_wait_thread.join();
    // callbacks that were never run
    for (auto pending = request_queue.take_all(); !pending.empty(); pending.pop()) {
        if (auto *callback = std::get_if<CallbackRequest>(&pending.front()))
            delete callback->callback;
    }

    context = nullptr;

    for (Submission &submission : submissions) {
        for (auto &cleanup : submission.cleanups)
            cleanup();
        submission = {};
    }

    overlay_renderer.destroy();
    screen_renderer.cleanup();
    lsfg::end_session();
    shader_cache.cleanup();
    surface_cache.cleanup();
    texture_cache.cleanup();

    {
        const std::lock_guard<std::mutex> lock(mapped_memories_mutex);
        for (auto &[address, mapping] : mapped_memories)
            mapping.block.destroy();
        mapped_memories.clear();
#ifdef VITA3K_IDENTITY_MEMORY
        last_mapping_end = 0;
#endif
    }
#ifdef VITA3K_IDENTITY_MEMORY
    guest_mirror.destroy();
#endif

    image_heap.free(blank_image.memory);
    blank_image = {};
    image_heap.destroy();
    for (Ring &ring : rings)
        ring.destroy();
    image_descriptors.destroy();
    sampler_descriptors.destroy();
    free_image_slots.clear();

    if (cmd)
        dkCmdBufDestroy(cmd);
    cmd = nullptr;
    if (pre_cmd)
        dkCmdBufDestroy(pre_cmd);
    pre_cmd = nullptr;
    for (Block &block : command_blocks)
        block.destroy();
    command_blocks.clear();
    free_command_chunks.clear();

    if (queue)
        dkQueueDestroy(queue);
    queue = nullptr;
    if (device)
        dkDeviceDestroy(device);
    device = nullptr;
}

// deko3d lays out images of 6 to 8 block rows with one-gob tiles, but describes them with two-gob tiles
static DkTileSize pick_tile_size(uint32_t height, uint32_t block_height) {
    const uint32_t rows = (height + block_height - 1) / block_height;
    const uint32_t gobs = (rows + rows / 2 + 7) / 8;
    uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3
        : gobs >= 4                            ? 2
        : gobs >= 2                            ? 1
                                               : 0;
    while (tile != 0 && rows <= (8U << (tile - 1)))
        tile--;
    return static_cast<DkTileSize>(tile);
}

bool DKState::create_image(Image &image, DkImageFormat format, uint32_t width, uint32_t height, uint32_t flags, uint32_t mip_levels, bool is_cube, uint32_t array_layers) {
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, device);
    maker.type = is_cube ? DkImageType_Cubemap : array_layers ? DkImageType_2DArray
                                                              : DkImageType_2D;
    maker.flags = flags | DkImageFlags_CustomTileSize;
    maker.format = format;
    maker.dimensions[0] = width;
    maker.dimensions[1] = height;
    maker.dimensions[2] = is_cube ? 6 : array_layers;
    maker.mipLevels = mip_levels;
    maker.tileSize = pick_tile_size(height, get_block_height(format));

    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    const uint64_t size = dkImageLayoutGetSize(&layout);
    const uint32_t alignment = dkImageLayoutGetAlignment(&layout);

    Allocation memory = image_heap.allocate(static_cast<uint32_t>(size), alignment);
    if (!memory) {
        // destroyed images hold memory until the GPU is done with them
        while (!memory && collect_submissions(true))
            memory = image_heap.allocate(static_cast<uint32_t>(size), alignment);
        if (!memory) {
            LOG_ERROR("No memory for a {}x{} image ({} KiB)", width, height, size / 1024);
            return false;
        }
    }

    image = {};
    dkImageInitialize(&image.handle, &layout, memory.block, memory.offset);
    image.memory = memory;
    image.format = format;
    image.width = width;
    image.height = height;
    image.mip_levels = mip_levels;
    image.is_cube = is_cube;
    image.array_layers = array_layers;
    return true;
}

void DKState::destroy_image(Image &image) {
    if (!image)
        return;

    defer([this, memory = image.memory, slot = image.slot]() {
        free_image_slot(slot);
        image_heap.free(memory);
    });
    image = {};
}

uint32_t DKState::allocate_image_slot(const DkImageView &view) {
    if (free_image_slots.empty()) {
        // slots are freed with the images, once the GPU is done with them
        while (free_image_slots.empty() && collect_submissions(true)) {
        }
        if (free_image_slots.empty()) {
            LOG_ERROR_ONCE("The image table is full");
            return BLANK_IMAGE_SLOT;
        }
    }

    const uint32_t slot = free_image_slots.back();
    free_image_slots.pop_back();
    dkImageDescriptorInitialize(reinterpret_cast<DkImageDescriptor *>(image_descriptors.cpu) + slot, &view, false, false);
    return slot;
}

void DKState::free_image_slot(uint32_t slot) {
    if (slot != BLANK_IMAGE_SLOT)
        free_image_slots.push_back(slot);
}

void DKState::write_sampler(uint32_t slot, const DkSampler &sampler) {
    dkSamplerDescriptorInitialize(reinterpret_cast<DkSamplerDescriptor *>(sampler_descriptors.cpu) + slot, &sampler);
}

#ifndef VITA3K_IDENTITY_MEMORY
// A mapping spanning several pool runs (not one contiguous host range) must not be imported.
static bool range_is_flat(const MemState &mem, Address addr, uint32_t size) {
    const uint8_t *const base = Ptr<uint8_t>(addr).get(mem);
    if (!base)
        return false;
    // 64-bit so a mapping ending at the 4 GiB boundary does not wrap.
    const uint64_t end = static_cast<uint64_t>(addr) + size;
    for (uint64_t page = align(static_cast<uint64_t>(addr) + 1, static_cast<uint64_t>(KiB(4))); page < end; page += KiB(4)) {
        if (Ptr<uint8_t>(static_cast<Address>(page)).get(mem) != base + (page - addr))
            return false;
    }
    return true;
}

// The library aborts when an import is refused, which the Switch 2 does for memory that is already imported
static bool is_importable([[maybe_unused]] const void *host, [[maybe_unused]] uint32_t size) {
#ifdef __SWITCH2__
    MemoryInfo info{};
    u32 page_info = 0;
    const u64 begin = reinterpret_cast<u64>(host);
    return R_SUCCEEDED(svcQueryMemory(&info, &page_info, begin)) && begin + size <= info.addr + info.size
        && (info.type & MemState_Type) == MemType_Heap && info.perm == Perm_Rw && !info.attr && !info.ipc_refcount && !info.device_refcount;
#else
    return true;
#endif
}
#endif

bool DKState::map_memory(MemState &mem, Ptr<void> address, uint32_t size) {
    MappedMemory mapping{ address.address(), size };

#ifndef VITA3K_IDENTITY_MEMORY
    // what is not imported is copied to the rings, draw by draw
    const bool is_imported = get_matching_mapping(address.address(), size) != 0;
    const bool can_import = import_guest_memory && !is_imported && (address.address() % KiB(4)) == 0 && (size % KiB(4)) == 0 && size > 0
        && is_valid_addr_range_size(mem, address.address(), size) && range_is_flat(mem, address.address(), size) && is_importable(address.get(mem), size);
    if (can_import && mapping.block.create(device, size, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached, address.get(mem)))
        LOG_INFO_ONCE("Guest memory import active: guest={} size={} KiB", log_hex(address.address()), size / 1024);
    else if (import_guest_memory && !is_imported)
        LOG_WARN("Mapping at {} ({} KiB) cannot be imported; copying what is read from it", log_hex(address.address()), size / 1024);
#endif

    const std::lock_guard<std::mutex> lock(mapped_memories_mutex);
#ifdef VITA3K_IDENTITY_MEMORY
    last_mapping_end = 0;
#endif
    mapped_memories.insert_or_assign(address.address(), std::move(mapping));
    return true;
}

void DKState::unmap_memory(MemState &mem, Ptr<void> address) {
    auto ite = mapped_memories.find(address.address());
    if (ite == mapped_memories.end()) {
        LOG_CRITICAL("Could not find mapped memory to erase");
        return;
    }

    // we need to wait in case the memory is being used
    wait_idle();
    // the wait thread can still have something to copy to it
    drain_request_queue(false);

    const std::lock_guard<std::mutex> lock(mapped_memories_mutex);
#ifdef VITA3K_IDENTITY_MEMORY
    guest_mirror.forget(ite->second.address, ite->second.size);
    cleaned_range_count = 0;
    last_mapping_end = 0;
#endif
    ite->second.block.destroy();
    mapped_memories.erase(ite);
}

#ifdef VITA3K_IDENTITY_MEMORY
// the bytes from address to the end of the mapping that has the most of them, at most size
static uint32_t get_mapped_size(const std::map<Address, MappedMemory, std::greater<Address>> &mappings, const Address address, const uint32_t size) {
    uint32_t result = 0;
    for (auto mapping = mappings.lower_bound(address); mapping != mappings.end() && result < size; ++mapping) {
        const uint64_t end = static_cast<uint64_t>(mapping->first) + mapping->second.size;
        if (end > address)
            result = std::max(result, static_cast<uint32_t>(std::min<uint64_t>(end - address, size)));
    }
    return result;
}

DkGpuAddr DKState::get_matching_mapping(Address address, uint32_t size) {
    if (!use_guest_mirror)
        return 0;
    const uint64_t end = static_cast<uint64_t>(address) + size;
    if (address < last_mapping_begin || end > last_mapping_end) {
        auto mapping = mapped_memories.lower_bound(address);
        while (mapping != mapped_memories.end() && static_cast<uint64_t>(mapping->first) + mapping->second.size < end)
            ++mapping;
        if (mapping == mapped_memories.end())
            return 0;
        last_mapping_begin = mapping->first;
        last_mapping_end = static_cast<uint64_t>(mapping->first) + mapping->second.size;
    }
    return guest_mirror.find(address, size);
}

DkBufExtents DKState::get_mapping_from(Address address, uint32_t size) {
    size = use_guest_mirror ? get_mapped_size(mapped_memories, address, size) : 0;
    const DkGpuAddr mirrored = guest_mirror.find(address, size);
    return mirrored ? DkBufExtents{ mirrored, size } : DkBufExtents{};
}
#else
DkGpuAddr DKState::get_matching_mapping(Address address, uint32_t size) {
    // A game can map a range inside one it already mapped. The nearest base below an address can
    // be such an inner range and need not reach the address, so walk down to the one enclosing it.
    for (auto mapping = mapped_memories.lower_bound(address); mapping != mapped_memories.end(); ++mapping) {
        const uint64_t end = static_cast<uint64_t>(mapping->first) + mapping->second.size;
        if (mapping->second.block && static_cast<uint64_t>(address) + size <= end)
            return mapping->second.block.gpu + (address - mapping->first);
    }
    return 0;
}

DkBufExtents DKState::get_mapping_from(Address address, uint32_t size) {
    for (auto mapping = mapped_memories.lower_bound(address); mapping != mapped_memories.end(); ++mapping) {
        const uint64_t end = static_cast<uint64_t>(mapping->first) + mapping->second.size;
        if (mapping->second.block && end > address)
            return { mapping->second.block.gpu + (address - mapping->first), static_cast<uint32_t>(std::min<uint64_t>(end - address, size)) };
    }
    return {};
}
#endif

void DKState::clean_guest_range(void *host, uint32_t size) {
#ifdef VITA3K_IDENTITY_MEMORY
    // faster than the ranges below, which are for the pages that the game keeps writing to
    if (guest_mirror.is_current(static_cast<Address>(reinterpret_cast<uintptr_t>(host)), size))
        return;
#endif
    if (cleaned_generation != texture_cache.hash_generation) {
        cleaned_generation = texture_cache.hash_generation;
        cleaned_range_count = 0;
    }

    const auto clean = [this](const uintptr_t from, const uintptr_t to) {
#ifdef VITA3K_IDENTITY_MEMORY
        guest_mirror.update(*mem, static_cast<Address>(from), to - from);
#else
        armDCacheClean(reinterpret_cast<void *>(from), to - from);
#endif
    };

    const uintptr_t begin = reinterpret_cast<uintptr_t>(host) & ~uintptr_t{ 63 };
    const uintptr_t end = (reinterpret_cast<uintptr_t>(host) + size + 63) & ~uintptr_t{ 63 };
    for (uint32_t i = 0; i < cleaned_range_count; i++) {
        CleanedRange &range = cleaned_ranges[i];
        if (begin >= range.begin && begin <= range.end) {
            if (end > range.end) {
                clean(range.end, end);
                range.end = end;
            }
            return;
        }
        if (end >= range.begin && end <= range.end) {
            clean(begin, range.begin);
            range.begin = begin;
            return;
        }
    }

    clean(begin, end);
    const uint32_t slot = cleaned_range_count < cleaned_ranges.size() ? cleaned_range_count++ : cleaned_range_next++ % cleaned_ranges.size();
    cleaned_ranges[slot] = { begin, end };
}

uint32_t DKState::get_features_mask() {
    return (uint32_t(features.use_texture_viewport) << 1)
        | (uint32_t(features.use_mask_bit) << 6)
        | (uint32_t(features.direct_fragcolor) << 7)
        | (uint32_t(features.support_clip_distance) << 10)
        | (uint32_t(features.force_full_precision) << 11)
        | (uint32_t(features.support_gxm_clip_planes) << 12);
}

int DKState::get_supported_filters() {
    return static_cast<int>(Filter::NEAREST) | static_cast<int>(Filter::BILINEAR) | static_cast<int>(Filter::BICUBIC) | static_cast<int>(Filter::FXAA) | static_cast<int>(Filter::FSR);
}

void DKState::set_screen_filter(const std::string_view &filter) {
    screen_renderer.set_filter(filter);
}

int DKState::get_max_anisotropic_filtering() {
    return 16;
}

void DKState::set_anisotropic_filtering(int anisotropic_filtering) {
    texture_cache.anisotropic_filtering = anisotropic_filtering;
}

int DKState::get_max_2d_texture_width() {
    return 16384;
}

void DKState::set_async_compilation(bool enable) {
    shader_cache.set_async_compilation(enable);
}

std::string_view DKState::get_gpu_name() {
#ifdef __SWITCH2__
    return "Drako3D";
#else
    return "Deko3D";
#endif
}

void DKState::precompile_shader(const ShadersHash &hash) {
    // compiled shaders are read from the pack when a draw first needs them
    programs_count_pre_compiled++;
}

bool DKState::prepare_shader(const SceGxmProgram &program) {
    return shader_cache.prepare_shader(program);
}

bool DKState::is_prepared(const std::string &signature) {
    return shader_cache.is_prepared(signature);
}

void DKState::set_prepared(const std::string &signature) {
    shader_cache.set_prepared(signature);
}

void DKState::preclose_action() {
    // Stop the GPU request wait thread before destruction begins.
    request_queue.abort();
}

void DKState::wait_gpu_idle() {
    wait_idle();
}

std::vector<uint32_t> DKState::dump_frame(DisplayState &display, uint32_t &width, uint32_t &height) {
    // only the render thread may use the queue, so there are no screenshots
    width = 0;
    height = 0;
    return {};
}

} // namespace renderer::deko3d
