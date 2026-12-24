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

#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/functions.h>
#include <renderer/shaders.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/vulkan/types.h>
#include <shader/usse_program_analyzer.h>

#include <array>
#include <config/state.h>
#include <display/state.h>
#include <chrono>
#include <atomic>
#include <algorithm>
#include <functional>
#include <mem/functions.h>
#include <mem/state.h>
#include <overlay/display_manager.h>
#include <overlay/shader_precompile_progress.h>
#include <util/log.h>
#include <util/switch_thread.h>
#ifdef __SWITCH__
#include <switch.h>

#include <concurrentqueue.h>
#endif

#include <memory>
#include <optional>
#include <thread>

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
#include <util/tracy.h>
#endif

struct FeatureState;

namespace renderer {
#ifdef __SWITCH__
// Every draw allocates several commands here and the render thread frees them
// moments later on another core, and newlib's dlmalloc serializes both behind
// one global lock. Recycle them through a lock-free pool instead.
static moodycamel::ConcurrentQueue<Command *> command_pool;

Command *generic_command_allocate() {
    // In batches, as they are freed
    struct Available {
        std::array<Command *, 64> commands;
        size_t count = 0;
        ~Available() {
            if (count > 0)
                command_pool.enqueue_bulk(commands.begin(), count);
        }
    };
    static thread_local Available available;
    if (available.count == 0)
        available.count = command_pool.try_dequeue_bulk(available.commands.begin(), available.commands.size());
    return available.count > 0 ? available.commands[--available.count] : new Command;
}

void generic_command_free(Command *cmd) {
    // The render thread frees every command the game's threads allocate, one
    // at a time: handing them back in batches keeps the queue's per-item work
    // (its producer lookup above all) off the per-draw path.
    struct PendingFree {
        std::vector<Command *> commands;
        ~PendingFree() {
            if (!commands.empty())
                command_pool.enqueue_bulk(commands.begin(), commands.size());
        }
    };
    static thread_local PendingFree pending;
    pending.commands.push_back(cmd);
    if (pending.commands.size() >= 64) {
        command_pool.enqueue_bulk(pending.commands.begin(), pending.commands.size());
        pending.commands.clear();
    }
}
#else
Command *generic_command_allocate() {
    return new Command;
}

void generic_command_free(Command *cmd) {
    delete cmd;
}
#endif

void complete_command(State &state, CommandHelper &helper, const int code) {
    auto lock = std::unique_lock(state.command_finish_one_mutex);
    helper.complete(code);
    state.command_finish_one.notify_all();
}

bool is_cmd_ready(MemState &mem, CommandList &command_list) {
    // we check if the cmd starts with a WaitSyncObject and if this is the case if it is ready
    if (!command_list.first || command_list.first->opcode != CommandOpcode::WaitSyncObject)
        return true;

    SceGxmSyncObject *sync = reinterpret_cast<Ptr<SceGxmSyncObject> *>(&command_list.first->data[0])->get(mem);
    const uint32_t timestamp = *reinterpret_cast<uint32_t *>(&command_list.first->data[sizeof(uint32_t)]);

    return sync->timestamp_current >= timestamp;
}

static renderer::SyncWaitResult wait_cmd(MemState &mem, CommandList &command_list) {
    // we assume here that the cmd starts with a WaitSyncObject

    SceGxmSyncObject *sync = reinterpret_cast<Ptr<SceGxmSyncObject> *>(&command_list.first->data[0])->get(mem);
    const uint32_t timestamp = *reinterpret_cast<uint32_t *>(&command_list.first->data[sizeof(uint32_t)]);

    // wait 500 micro seconds and then return in case should_display is set to true
    return renderer::wishlist(sync, timestamp, 500);
}

// Commands that neither signal the guest nor use guest memory queued work writes
static bool can_run_before_completions(CommandOpcode opcode) {
    switch (opcode) {
    case CommandOpcode::Draw:
    case CommandOpcode::SetState:
    case CommandOpcode::SetContext:
    case CommandOpcode::SyncSurfaceData:
    case CommandOpcode::WaitSyncObject:
    case CommandOpcode::NewFrame:
        return true;
    default:
        return false;
    }
}

static void process_batch(renderer::State &state, const FeatureState &features, MemState &mem, Config &config, CommandList &command_list) {
#ifdef TRACY_ENABLE
    TRACY_FUNC_COMMANDS(process_batch);
    if (_tracy_activation_state) {
        size_t cmd_count = 0;
        for (Command *c = command_list.first; c != nullptr; c = c->next) {
            cmd_count++;
        }
        ZoneTextF("Commands: %zu", cmd_count);
    }
#endif

    using CommandHandlerFunc = decltype(cmd_handle_set_context);

    using CommandHandler = CommandHandlerFunc *;
    static const auto handlers = [] {
        constexpr size_t handler_count = static_cast<size_t>(CommandOpcode::DestroyContext) + 1;
        std::array<CommandHandler, handler_count> result{};
        const auto set = [&result](CommandOpcode opcode, CommandHandler handler) {
            result[static_cast<size_t>(opcode)] = handler;
        };
        set(CommandOpcode::SetContext, cmd_handle_set_context);
        set(CommandOpcode::SyncSurfaceData, cmd_handle_sync_surface_data);
        set(CommandOpcode::MidSceneFlush, cmd_handle_mid_scene_flush);
        set(CommandOpcode::CreateContext, cmd_handle_create_context);
        set(CommandOpcode::CreateRenderTarget, cmd_handle_create_render_target);
        set(CommandOpcode::MemoryMap, cmd_handle_memory_map);
        set(CommandOpcode::MemoryUnmap, cmd_handle_memory_unmap);
        set(CommandOpcode::Draw, cmd_handle_draw);
        set(CommandOpcode::TransferCopy, cmd_handle_transfer_copy);
        set(CommandOpcode::TransferDownscale, cmd_handle_transfer_downscale);
        set(CommandOpcode::TransferFill, cmd_handle_transfer_fill);
        set(CommandOpcode::Nop, cmd_handle_nop);
        set(CommandOpcode::SetState, cmd_handle_set_state);
        set(CommandOpcode::SignalSyncObject, cmd_handle_signal_sync_object);
        set(CommandOpcode::WaitSyncObject, cmd_handle_wait_sync_object);
        set(CommandOpcode::SignalNotification, cmd_handle_notification);
        set(CommandOpcode::SetScreenFilter, cmd_handle_set_screen_filter);
        set(CommandOpcode::NewFrame, cmd_new_frame);
        set(CommandOpcode::DestroyRenderTarget, cmd_handle_destroy_render_target);
        set(CommandOpcode::DestroyContext, cmd_handle_destroy_context);
        return result;
    }();

    // the guest may have written textures since the previous command list
    state.get_texture_cache()->invalidate_hashes();

    if (command_list.context)
        state.context = command_list.context;

    Command *cmd = command_list.first;

    // Take a batch, and execute it. Hope it's not too large
    do {
        if (cmd == nullptr) {
            break;
        }
        // the thread of the game wrote it, so it is in the cache of another core
        __builtin_prefetch(cmd->next);

        if (!can_run_before_completions(cmd->opcode))
            state.completions.run(state, mem, true);

        // draws and state changes neither write guest memory nor let the guest write it in between
        if (cmd->opcode != CommandOpcode::Draw && cmd->opcode != CommandOpcode::SetState)
            state.get_texture_cache()->invalidate_hashes();

        const size_t opcode = static_cast<size_t>(cmd->opcode);
        const CommandHandler handler = opcode < handlers.size() ? handlers[opcode] : nullptr;
        if (!handler) {
            LOG_ERROR("Unimplemented command opcode {}", static_cast<int>(cmd->opcode));
        } else {
            CommandHelper helper(cmd);
            handler(state, mem, config, helper, features, command_list.context);
        }

        Command *last_cmd = cmd;
        cmd = cmd->next;

        if (command_list.context) {
            command_list.context->free_func(last_cmd);
        } else {
            generic_command_free(last_cmd);
        }
    } while (true);
}

static size_t process_batches_until_display(renderer::State &state, const FeatureState &features, MemState &mem, Config &config, int64_t max_wait_ms) {
    auto max_time = duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() + max_wait_ms;
    size_t batches_processed = 0;

    while (!state.should_display) {
        if (state.render_abort.load(std::memory_order_relaxed))
            return batches_processed;

        // overlay requested an async present
        if (state.async_flip_requested.load(std::memory_order_relaxed))
            return batches_processed;

        // a request of another thread, such as a screenshot, waits for the render loop
        if (state.render_tasks_pending.load(std::memory_order_relaxed))
            return batches_processed;

        // before the next command, which may wait for the thread that reads
        run_cpu_reads(state);
        state.completions.run(state, mem, false);

        // The guest is stopped, so what the next commands wait for cannot happen: they stay in the queue
        if (state.paused.load(std::memory_order_relaxed)) {
            if (duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() >= max_time)
                return batches_processed;
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }

        if (!state.completions.has_thread() && !state.completions.empty()) {
            // nothing else to do, so waiting for the GPU costs nothing
            auto next = state.command_buffer_queue.top(1);
            if (!next || !is_cmd_ready(mem, *next))
                state.completions.run(state, mem, true);
        }

        // Queue waits are expressed in microseconds. Wait about 3 ms instead of
        // polling every 3 us, which would keep the renderer busy while idle.
        switch_trace(SwitchTrace::RenderIdleBegin);
        auto cmd_list = state.command_buffer_queue.top(3000);
        switch_trace(SwitchTrace::RenderIdleEnd, cmd_list ? 1 : 0);

        if (!cmd_list || !is_cmd_ready(mem, *cmd_list)) {
            // beginning of the game or homebrew not using gxm
            if (state.context == nullptr)
                return batches_processed;

            // keep the old behavior for opengl with vsync as it looks like the new one causes some issues
            // Not on the 32-bit Switch, where OpenGL is the only renderer: returning
            // here presents a frame, blocking this thread in a vsync swap for up to
            // 16 ms, each time the game's next commands are not ready yet, while the
            // game waits on exactly those commands, and it shows frames the game is
            // still drawing. There OpenGL waits for the commands as Vulkan does,
            // and presents when the game flips.
#ifndef VITA3K_SWITCH32
            if (state.current_backend == Backend::OpenGL && config.current_config.v_sync)
                return batches_processed;
#endif

            renderer::SyncWaitResult wait_result = renderer::SyncWaitResult::TimedOut;
            if (cmd_list) {
                switch_trace(SwitchTrace::RenderSyncBegin);
                wait_result = wait_cmd(mem, *cmd_list);
                switch_trace(SwitchTrace::RenderSyncEnd, static_cast<uint32_t>(wait_result));
            }
            if (!cmd_list || wait_result != renderer::SyncWaitResult::Ready) {
                if (wait_result == renderer::SyncWaitResult::Shutdown)
                    return batches_processed;

                if (state.async_flip_requested.load(std::memory_order_relaxed))
                    return batches_processed;

                auto curr_time = duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                if (curr_time >= max_time)
                    // display a frame even though the game is not diplaying anything
                    return batches_processed;

                // this mean the command is still not ready, check if we can display it again
                continue;
            }
        }

#ifdef TRACY_ENABLE
        if (TracyIsConnected) {
            TracyPlot("Command Queue Depth", static_cast<int64_t>(state.command_buffer_queue.size()));
        }
#endif

        cmd_list = state.command_buffer_queue.pop();
        if (!cmd_list)
            return batches_processed;
        switch_trace(SwitchTrace::RenderListBegin);
        process_batch(state, features, mem, config, *cmd_list);
        switch_trace(SwitchTrace::RenderListEnd);
        batches_processed++;
    }

    return batches_processed;
}

size_t process_batches(renderer::State &state, const FeatureState &features, MemState &mem, Config &config, int64_t max_wait_ms) {
    const auto batches = process_batches_until_display(state, features, mem, config, max_wait_ms);
    // the game may wait on these notifications while we present
    state.completions.run(state, mem, true);
    return batches;
}

void reset_command_list(CommandList &command_list) {
    command_list.first = nullptr;
    command_list.last = nullptr;
}

// Requests of other threads that need the GL context of the render thread, such as screenshots
static void run_render_tasks(renderer::State &state) {
    std::vector<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> guard(state.render_tasks_mutex);
        tasks.swap(state.render_tasks);
        state.render_tasks_pending = false;
    }
    for (auto &task : tasks)
        task();
}

static void render_loop(renderer::State &state, DisplayState &display, GxmState &gxm, MemState &mem, Config &config) {
    // On core 3 the render thread sits at the lowest priority behind every helper
    // and system thread there; in draw-bound scenes that cost about a fifth of
    // its draws. The app cores let it preempt the guest as soon as work arrives.
    if (config.switch_render_on_helper_core)
        switch_pin_to_hardware_priority("render thread", 63);
    else
        switch_pin_above_guest("render thread");
    state.render_thread_id = std::this_thread::get_id();
    // the loop has several ways out
    struct ClearThreadId {
        renderer::State &state;
        ~ClearThreadId() { state.render_thread_id = std::thread::id(); }
    } clear_thread_id{ state };

    renderer::mark_renderer_thread();
    if (state.precompile_requested) {
        // Compiling the shader cache is CPU bound and only ever draws a progress
        // bar, so trade the GPU clock for the CPU one. The guard ends with this
        // block, before the game's first frame.
        const SwitchCpuBoost boost("shader precompile");

        auto progress_overlay = state.overlay_manager
            ? state.overlay_manager->create<overlay::shader_precompile_progress>()
            : std::shared_ptr<overlay::shader_precompile_progress>();

        if (progress_overlay && !state.precompile_bg_path.empty()) {
            auto bg = std::make_unique<overlay::image_info>(state.precompile_bg_path);
            if (bg->get_data())
                progress_overlay->set_background_image(std::move(bg));
        }

        // A held plays the game now, B held goes back to the home screen. A second's hold,
        // begun on this screen, so nothing happens by accident: a tap, a button already
        // down as the screen came, or a controller left alone does nothing. Either way what
        // preparation made stays on file (marked cut short) and the game's next start goes
        // on from there; the shaders on file load as the game needs them. Read with a pad
        // state of its own: the game's input is polled on the main thread.
        enum class Choice { none, play, back };
        Choice choice = Choice::none;
#ifdef __SWITCH__
        constexpr float HOLD_NS = 1e9f;
        PadState choice_pad{};
        padInitializeDefault(&choice_pad);
        padUpdate(&choice_pad);
        uint64_t held_button = 0, held_since = 0;
        if (progress_overlay)
            progress_overlay->show_choices();
#endif
        const auto choice_made = [&] {
#ifdef __SWITCH__
            if (choice == Choice::none && progress_overlay) {
                padUpdate(&choice_pad);
                const uint64_t down = padGetButtonsDown(&choice_pad), held = padGetButtons(&choice_pad);
                const uint64_t now = armGetSystemTick();
                if (held_button && !(held & held_button))
                    held_button = 0; // let go before the second: nothing
                if (!held_button && (down & (HidNpadButton_A | HidNpadButton_B))) {
                    held_button = (down & HidNpadButton_A) ? HidNpadButton_A : HidNpadButton_B;
                    held_since = now;
                }
                float fraction = 0.f;
                if (held_button) {
                    fraction = static_cast<float>(armTicksToNs(now - held_since)) / HOLD_NS;
                    if (fraction >= 1.f)
                        choice = held_button == HidNpadButton_A ? Choice::play : Choice::back;
                }
                progress_overlay->set_hold(held_button == HidNpadButton_A ? 1 : held_button == HidNpadButton_B ? 2 : 0, fraction);
            }
#endif
            return choice != Choice::none;
        };

        int prepare_total = 0;
        if (state.prepare_search) {
            // Shader preparation (State::prepare_search): the search reads the game's files
            // on its own thread and hands each program it finds to translators on the
            // application cores, while this thread draws the progress. The list is saved
            // only when the search finished and every program it found was seen, so an
            // interrupted start prepares again next time.
            ShaderPrepareFeed feed;
            std::atomic<int> done{ 0 }, prepared{ 0 };
            std::atomic<bool> search_complete{ false };
            std::thread search([&] {
#ifdef __SWITCH__
                switch_pin_to_app_cores("shader search thread");
#endif
                try {
                    state.prepare_search(feed);
                } catch (const std::exception &error) {
                    LOG_WARN("Shader preparation stopped reading the game's files: {}", error.what());
                }
                // A file it could not read must not make every start prepare again:
                // only quitting during the step leaves the list unsaved.
                search_complete = !feed.stop.load();
                feed.finish();
            });
            const auto worker = [&] {
#ifdef __SWITCH__
                switch_pin_to_app_cores("shader prepare thread");
#endif
                for (;;) {
                    std::vector<uint32_t> words;
                    {
                        std::unique_lock lock(feed.mutex);
                        feed.changed.wait(lock, [&] { return feed.taken < feed.programs.size() || feed.finished || feed.stop.load(); });
                        if (feed.stop.load() || feed.taken == feed.programs.size())
                            return;
                        words = std::move(feed.programs[feed.taken++]);
                    }
                    // The search may be waiting for room (ShaderPrepareFeed::add).
                    feed.changed.notify_all();
                    // A program the translator does not finish held the whole step at 99%
                    // for good (The Amazing Spider-Man: a few of the 35,000 it finds took
                    // 15 minutes or never ended, on all three cores): each gets a minute,
                    // about ten times the slowest seen, then it is left to the game.
                    const auto program_start = std::chrono::steady_clock::now();
                    shader::usse::set_translation_deadline(program_start + std::chrono::seconds(60));
                    try {
                        if (state.prepare_shader(*reinterpret_cast<const SceGxmProgram *>(words.data())))
                            prepared.fetch_add(1, std::memory_order_relaxed);
                    } catch (const std::exception &error) {
                        LOG_WARN("Shader preparation left a program to the game after {} ms: {}",
                            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - program_start).count(), error.what());
                    }
                    shader::usse::set_translation_deadline(std::chrono::steady_clock::time_point::max());
                    done.fetch_add(1, std::memory_order_relaxed);
                }
            };
            std::vector<std::thread> workers;
            const unsigned worker_count = std::clamp(std::thread::hardware_concurrency(), 1u, 3u);
            for (unsigned i = 0; i < worker_count; ++i)
                workers.emplace_back(worker);

            // The bar weighs reading against translating: one translation takes about as
            // long as reading this many bytes from the card.
            constexpr uint64_t BYTES_PER_PROGRAM = 1ull << 20;
            uint64_t shown = 0;
            // Every minute, what is prepared so far goes on file as cut short, so a start
            // closed during this step (from the HOME menu) goes on from there next time
            // rather than translating everything again. Written on a thread of its own:
            // a card can take seconds.
            std::thread checkpoint;
            std::atomic<bool> checkpoint_busy{ false };
            auto next_checkpoint = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            int checkpoint_prepared = 0;
            for (;;) {
                if (state.render_abort.load(std::memory_order_relaxed) || choice_made()) {
                    {
                        std::lock_guard lock(feed.mutex);
                        feed.stop = true;
                    }
                    shader::usse::stop_translations(true); // a slow program may have most of a minute left
                    feed.changed.notify_all();
                    break;
                }
                size_t found = 0;
                bool finished = false;
                {
                    std::lock_guard lock(feed.mutex);
                    found = feed.programs.size();
                    finished = feed.finished;
                }
                const int translated = done.load(std::memory_order_relaxed);
                if (finished && static_cast<size_t>(translated) >= found)
                    break;
                if (const auto now = std::chrono::steady_clock::now(); now >= next_checkpoint && !checkpoint_busy.load()) {
                    next_checkpoint = now + std::chrono::seconds(60);
                    const int now_prepared = prepared.load(std::memory_order_relaxed);
                    if (now_prepared != checkpoint_prepared && !state.prepare_signature.empty()) {
                        checkpoint_prepared = now_prepared;
                        if (checkpoint.joinable())
                            checkpoint.join();
                        // (Out of memory here is a missed list, not the end of the game.)
                        try {
                            checkpoint_busy = true;
                            checkpoint = std::thread([&state, &checkpoint_busy, hashes = state.prepared_shaders_copy(), signature = state.prepare_signature] {
                                try {
                                    renderer::save_prepared_checkpoint(state, signature, hashes);
                                } catch (const std::exception &error) {
                                    LOG_WARN("Shader preparation: the list so far was not written: {}", error.what());
                                }
                                checkpoint_busy = false;
                            });
                        } catch (const std::exception &error) {
                            checkpoint_busy = false;
                            LOG_WARN("Shader preparation: the list so far was not written: {}", error.what());
                        }
                    }
                }
                state.precompile_progress = translated;
                const uint64_t whole = feed.bytes_total.load() + BYTES_PER_PROGRAM * found;
                const uint64_t part = std::min(feed.bytes_done.load(), feed.bytes_total.load()) + BYTES_PER_PROGRAM * translated;
                if (whole > 0)
                    shown = std::max(shown, std::min<uint64_t>(part * 1000 / whole, 999));
                if (progress_overlay && state.set_current()) {
                    progress_overlay->set_progress(overlay::shader_precompile_progress::stage::loading, translated, static_cast<int>(found), shown / 1000.f);
                    state.last_present_is_new_frame = state.should_display;
                    state.render_frame(display, gxm, mem);
                    state.swap_window();
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            }
            search.join();
            for (auto &thread : workers)
                thread.join();
            shader::usse::stop_translations(false);
            if (checkpoint.joinable())
                checkpoint.join(); // before the finished list, which replaces it
            prepare_total = static_cast<int>(feed.programs.size());
            LOG_INFO("Shader preparation: {} of {} programs translated ahead of the game", prepared.load(), prepare_total);
            // Skipped, or the game closed: what was made since the last minute's list
            // goes on file too.
            state.prepare_cut_short = feed.stop.load();
            if (feed.stop.load() && !state.prepare_signature.empty() && prepared.load() != checkpoint_prepared) {
                try {
                    renderer::save_prepared_checkpoint(state, state.prepare_signature, state.prepared_shaders_copy());
                } catch (const std::exception &error) {
                    LOG_WARN("Shader preparation: the list so far was not written: {}", error.what());
                }
            }
            if (choice != Choice::none)
                LOG_INFO("Shader preparation: {} after {} of {} programs; the rest at the game's next start",
                    choice == Choice::play ? "A held, the game starts now" : "B held, back to the home screen", done.load(), prepare_total);
            if (search_complete && !feed.stop.load() && done.load() == prepare_total)
                save_prepared_shaders(state, state.prepare_signature);
            state.prepare_search = nullptr;
        }

        const int precompile_count = static_cast<int>(state.precompile_queue.size());
        const int total = prepare_total + precompile_count;
        state.precompile_total = total;
        const auto precompile_start = std::chrono::steady_clock::now();
        auto stage_start = precompile_start;
        auto last_overlay_update = precompile_start;
        std::optional<renderer::State::PrecompileStage> current_stage;
        double loading_ms = 0;

        if (precompile_count > 0 && choice == Choice::none && state.set_current()) {
            state.precompile_stop = false;
            state.precompile_shaders(state.precompile_queue, config, [&](renderer::State::PrecompileStage stage, int done, int stage_total) {
                using Stage = renderer::State::PrecompileStage;
                const auto now = std::chrono::steady_clock::now();
                const bool stage_changed = current_stage != stage;
                if (stage_changed) {
                    if (current_stage == Stage::Loading)
                        loading_ms = std::chrono::duration<double, std::milli>(now - stage_start).count();
                    current_stage = stage;
                    stage_start = now;
                }
                // the stages count shaders and links, this is in programs
                if (stage == Stage::Compiling)
                    state.precompile_progress = prepare_total + (stage_total > 0 ? static_cast<int>(static_cast<int64_t>(done) * precompile_count / stage_total) : precompile_count);

                run_render_tasks(state);
                // Show each stage from its start and once it ends, otherwise at most every 100 ms: a frame
                // waits for the screen, so with thousands of shaders on file showing the count took minutes.
                if (progress_overlay && (stage_changed || done == stage_total || now - last_overlay_update >= std::chrono::milliseconds(100))) {
                    if (choice_made())
                        state.precompile_stop = true;
                    progress_overlay->set_progress(stage == Stage::Loading ? overlay::shader_precompile_progress::stage::loading : overlay::shader_precompile_progress::stage::compiling, done, stage_total);
                    state.last_present_is_new_frame = state.should_display;
                    state.render_frame(display, gxm, mem);
                    state.swap_window();
                    // after the swap: with v-sync it waits for the next retrace, which must not count as work
                    last_overlay_update = std::chrono::steady_clock::now();
                }
            });
        }
        if (precompile_count > 0) {
            const auto precompile_end = std::chrono::steady_clock::now();
            const double precompile_ms = std::chrono::duration<double, std::milli>(precompile_end - precompile_start).count();
            LOG_INFO("Processed {} of {} programs to precompile in {:.1f} ms (loading {:.1f} ms, compiling {:.1f} ms)", state.precompile_progress, total, precompile_ms,
                loading_ms, current_stage == renderer::State::PrecompileStage::Compiling ? std::chrono::duration<double, std::milli>(precompile_end - stage_start).count() : 0.0);
        }

        state.precompile_queue.clear();

        if (progress_overlay) {
            if (!state.set_current()) {
                state.done_current();
                return;
            }
            progress_overlay->set_background_only();
            state.last_present_is_new_frame = state.should_display;
            state.render_frame(display, gxm, mem);
            state.swap_window();
        }

        if (choice == Choice::back)
            state.precompile_back_requested.store(true, std::memory_order_release);
    }

    if (!state.precompile_requested
        && state.overlay_manager
        && !state.precompile_bg_path.empty()) {
        auto loading = state.overlay_manager->create<overlay::shader_precompile_progress>();
        if (loading) {
            if (!state.set_current()) {
                state.done_current();
                return;
            }
            auto bg = std::make_unique<overlay::image_info>(state.precompile_bg_path);
            if (bg->get_data())
                loading->set_background_image(std::move(bg));
            loading->set_background_only();
            state.last_present_is_new_frame = state.should_display;
            state.render_frame(display, gxm, mem);
            state.swap_window();
        }
    }
#ifdef TRACY_ENABLE
    uint64_t last_vblank_count = display.vblank_count.load(std::memory_order_relaxed);
    auto last_frame_time = std::chrono::steady_clock::now();
#endif

    auto last_present = std::chrono::steady_clock::now();
    try {
        while (!state.render_abort.load(std::memory_order_relaxed)) {
#ifdef TRACY_ENABLE
            ZoneScopedN("Game rendering");
#endif
            if (!state.set_current())
                break;

            size_t batches_processed = process_batches(state, state.features, mem, config, 500);

            if (state.paused.load(std::memory_order_relaxed) && !config.current_config.v_sync)
                std::this_thread::sleep_for(std::chrono::milliseconds(16));

            if (state.render_abort.load(std::memory_order_relaxed))
                break;

            run_render_tasks(state);

            // OpenGL with vsync returns whenever the queue is empty; presenting the same frame again only burns CPU
            if (!state.should_display && !state.async_flip_requested.load(std::memory_order_relaxed)
                && state.current_backend == Backend::OpenGL && config.current_config.v_sync
                && std::chrono::steady_clock::now() - last_present < std::chrono::milliseconds(100)) {
                auto next = state.command_buffer_queue.top(1000);
                // top only waits while the queue is empty, a list waiting on a sync object must be waited on here
                if (next && !is_cmd_ready(mem, *next))
                    wait_cmd(mem, *next);
                continue;
            }
            last_present = std::chrono::steady_clock::now();

            if (state.overlay_manager) {
                auto precompile = state.overlay_manager->get<overlay::shader_precompile_progress>();
                if (precompile) {
                    DisplayFrameInfo peek;
                    {
                        std::lock_guard<std::mutex> guard(display.display_info_mutex);
                        peek = display.next_rendered_frame;
                    }
                    if (peek.base) {
                        state.overlay_manager->remove<overlay::shader_precompile_progress>();
                    }
                }
            }

            state.last_present_is_new_frame = state.should_display;
            state.render_frame(display, gxm, mem);
            state.swap_window();
            state.async_flip_requested.store(false, std::memory_order_relaxed);

#ifdef TRACY_ENABLE
            const uint64_t current_vblank = display.vblank_count.load(std::memory_order_relaxed);
            const uint64_t delta_vblank = current_vblank - last_vblank_count;
            last_vblank_count = current_vblank;

            const auto now = std::chrono::steady_clock::now();
            const double frame_time_ms = std::chrono::duration<double, std::milli>(now - last_frame_time).count();
            last_frame_time = now;

            if (TracyIsConnected) {
                const uint64_t total_mapped = GiB(4) - mem_available(mem);

                TracyPlotConfig("Frame Time (ms)", tracy::PlotFormatType::Number, false, true, 0);
                TracyPlotConfig("VBlanks / Frame", tracy::PlotFormatType::Number, true, false, 0);
                TracyPlotConfig("Batches / Frame", tracy::PlotFormatType::Number, true, false, 0);
                TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);

                TracyPlot("Frame Time (ms)", frame_time_ms);
                TracyPlot("VBlanks / Frame", static_cast<int64_t>(delta_vblank));
                TracyPlot("Batches / Frame", static_cast<int64_t>(batches_processed));
                TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_mapped));

                ZoneTextF("VBlanks: %llu | Batches: %zu | Frame Time: %.2f ms", static_cast<unsigned long long>(delta_vblank), batches_processed, frame_time_ms);

                uint32_t width = 0, height = 0;
                std::vector<uint32_t> frame_buf = state.dump_frame(display, width, height);
                if (!frame_buf.empty() && width > 0 && height > 0) {
                    constexpr uint32_t image_width = 480;
                    constexpr uint32_t image_height = 272;
                    static std::array<uint32_t, image_width * image_height> frame_image;

                    // An upscaled dump can be too big, so always downscale it to 480x272
                    for (uint32_t y = 0; y < image_height; ++y) {
                        const uint32_t source_y = y * height / image_height;
                        for (uint32_t x = 0; x < image_width; ++x) {
                            const uint32_t source_x = x * width / image_width;
                            frame_image[y * image_width + x] = frame_buf[source_y * width + source_x] | 0xFF000000;
                        }
                    }

                    FrameImage(frame_image.data(), image_width, image_height, 0, false);
                }
            }
            FrameMark;
#endif
        }
    } catch (const std::exception &e) {
        // A lost Vulkan device cannot produce another frame, and letting the
        // failed submit unwind into std::terminate tears the process down under
        // every other thread. Flag the session to close cleanly instead.
        LOG_CRITICAL("Render thread stopped: {}", e.what());
        state.render_abort = true;
        state.device_lost.store(true, std::memory_order_release);
        state.command_finish_one.notify_all();
        state.display_frame_done.notify_all();
    }

    state.done_current();
}

void start_render_thread(State &state, DisplayState &display, GxmState &gxm, MemState &mem, Config &config) {
    state.render_abort = false;
    state.submitted_display_frames.store(0, std::memory_order_relaxed);
    state.consumed_display_frames.store(0, std::memory_order_relaxed);
    state.completed_display_frames.store(0, std::memory_order_relaxed);
    state.render_thread = std::make_unique<std::thread>(render_loop, std::ref(state), std::ref(display), std::ref(gxm), std::ref(mem), std::ref(config));
}

void stop_render_thread(State &state) {
    state.render_abort = true;
    state.display_frame_done.notify_all();
    state.command_buffer_queue.abort();
    if (state.render_thread && state.render_thread->joinable())
        state.render_thread->join();
    state.render_thread.reset();
    state.render_thread_id = std::thread::id();
    // Its work writes to guest memory, which goes away before the renderer
    if (state.completions.has_thread())
        state.completions.stop(state);

    // lists that were never processed still own the payloads of their commands
    auto pending = state.command_buffer_queue.take_all();
    for (; !pending.empty(); pending.pop()) {
        CommandList &list = pending.front();
        for (Command *cmd = list.first; cmd != nullptr;) {
            Command *next = cmd->next;
            destroy_command_payload(*cmd);
            if (list.context)
                list.context->free_func(cmd);
            else
                generic_command_free(cmd);
            cmd = next;
        }
    }
    state.command_buffer_queue.reset();
}

} // namespace renderer
