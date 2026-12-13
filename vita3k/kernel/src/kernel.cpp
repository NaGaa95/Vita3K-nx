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

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
#endif

#include <cpu/arm.h>
#include <cpu/common.h>
#include <kernel/state.h>
#include <util/switch_thread.h>
#include <mem/functions.h>

#include <kernel/thread/thread_state.h>

#include <cpu/native.h>
#include <cpu/state.h>
#include <mem/ptr.h>
#include <util/log.h>

#include <SDL3/SDL_thread.h>

#include <algorithm>
#include <limits>
#include <random>
#include <utility>

#ifdef __SWITCH__
extern "C" {
#include <switch/kernel/random.h>
}
#endif

int CorenumAllocator::new_corenum() {
    const std::lock_guard<std::mutex> guard(lock);

    uint32_t size = 1;
    return alloc.allocate_from(0, size);
}

void CorenumAllocator::free_corenum(const int num) {
    const std::lock_guard<std::mutex> guard(lock);
    alloc.free(num, 1);
}

void CorenumAllocator::set_max_core_count(const std::size_t max) {
    const std::lock_guard<std::mutex> guard(lock);
    alloc.set_maximum(max);
}

// TODO implement cross platform debug thread name setter and eliminate SDL thread
struct ThreadParams {
    KernelState *kernel = nullptr;
    // Passed in rather than looked up, since the guest may delete the thread before it starts
    ThreadStateRef thread;
};

namespace {
thread_local ThreadStateRef current_thread;
}

static int SDLCALL thread_function(void *data) {
    assert(data != nullptr);
    std::unique_ptr<ThreadParams> params(static_cast<ThreadParams *>(data));
    KernelState *const kernel = params->kernel;
    ThreadStateRef thread = std::move(params->thread);
    params.reset();
    switch_pin_to_app_cores("guest CPU thread");
    switch_apply_guest_thread_priority(thread->get_priority());
    switch_apply_guest_thread_affinity(thread->init_affinity_mask);
    switch_perf_register(thread->name[0] != '\0' ? thread->name : "guest thread");
#ifdef TRACY_ENABLE
    if (thread->name[0] != '\0') {
        tracy::SetThreadName(thread->name);
    } else {
        std::string th_name = "TID:" + std::to_string(thread->id);
        tracy::SetThreadName(th_name.c_str());
    }
#endif

    current_thread = thread;
    thread->run_loop();
    current_thread = nullptr;
    const uint32_t r0 = thread->cpu->get_reg(0);
    const SceUID id = thread->id;
    const int processor_id = thread->cpu->processor_id;
    // release our reference first so the erase below destroys the ThreadState before process_exit() is woken
    thread = nullptr;

    {
        std::lock_guard<std::mutex> lock(kernel->mutex);
        kernel->threads.erase(id);
        kernel->corenum_allocator.free_corenum(processor_id);
        kernel->thread_deleted_cond.notify_all();
    }

    switch_perf_unregister();
    return r0;
}

KernelState::KernelState()
    : debugger(*this) {
#ifdef __SWITCH__
    // std::random_device is not usable on Horizon
    random_generator.seed(randomGet64());
#else
    random_generator.seed(std::random_device{}());
#endif
}

bool KernelState::init(MemState &mem, const CallImportFunc &call_import, bool cpu_opt) {
    self_auth_info.reset();
    // A new process registers its own libkernel addresses
    libkernel_addresses = {};
    timers.start();
    corenum_allocator.set_max_core_count(MAX_CORE_COUNT);
    start_tick = rtc_get_ticks(rtc_base_ticks());
    base_tick = { rtc_base_ticks() };
    last_process_time = 0;
    this->call_import = call_import;
    this->cpu_opt = cpu_opt;

#ifdef VITA3K_NATIVE_CPU
    // Guest code runs natively: returning here branches back to Vita3K (ARM).
    halt_instruction = alloc_block(mem, NATIVE_HALT_CODE_SIZE, "halt_instruction");
    native_make_halt_code(halt_instruction.get_ptr<uint32_t>().get(mem));
    if (!set_guest_code_executable(mem, halt_instruction.get(), NATIVE_HALT_CODE_SIZE))
        return false;
#else
    // Generate halt instruction (NOP + WFI)
    halt_instruction = alloc_block(mem, 4, "halt_instruction");
    const auto halt_ptr = halt_instruction.get_ptr<uint16_t>().get(mem);
    halt_ptr[0] = arm::THUMB_NOP;
    halt_ptr[1] = arm::THUMB_WFI;
#endif

    return true;
}

void KernelState::load_process_param(MemState &mem, Ptr<uint32_t> ptr) {
    const SceProcessParam *param = ptr.cast<SceProcessParam>().get(mem);
    if (param->version == 0) {
        // Homebrews built with old vitasdk
        process_param = nullptr;
        return;
    }
    process_param = ptr.cast<SceProcessParam>();
    // VAR_NID(__sce_libcparam, 0xDF084DFA)
    // no memory leak because we don't allocate memory for this variable intially
    export_nids[0xDF084DFA] = process_param.get(mem)->sce_libc_param.address();
}

void KernelState::set_memory_watch(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &thread : threads) {
        auto &cpu = *thread.second->cpu;
        if (enabled != cpu.get_log_mem()) {
            if (enabled)
                cpu.set_log_mem(true);
            else
                cpu.set_log_mem(false);
        }
    }
}

void KernelState::invalidate_jit_cache(Address start, size_t length) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &[_, thread] : threads) {
        thread->cpu->invalidate_jit_cache(start, length);
    }
}

void KernelState::random_numbers(std::span<uint64_t> out) {
    const std::lock_guard<std::mutex> lock(random_mutex);
    // By reference, so the shared generator advances
    std::ranges::generate(out, std::ref(random_generator));
}

uint64_t KernelState::process_time() {
    // The clock doesn't go back by the few milliseconds that a pause can be off by. A bigger step back is a long pause
    // that was just left out: waiting for it would stop the clock.
    constexpr uint64_t max_step_back = 100'000;

    const uint64_t time = rtc_get_ticks(base_tick.tick) - start_tick;
    uint64_t last = last_process_time.load(std::memory_order_relaxed);
    do {
        if (last - time <= max_step_back)
            return last;
    } while (!last_process_time.compare_exchange_weak(last, time, std::memory_order_relaxed));
    return time;
}

uint64_t KernelState::process_time_at(uint64_t clock_time) const {
    // The process started at the host clock time start_tick - base_tick.tick
    return clock_time - (start_tick - base_tick.tick);
}

ThreadStateRef KernelState::get_thread(SceUID thread_id) {
    // A thread finds itself without the table lock. It is only deleted once its run has ended.
    if (current_thread && current_thread->id == thread_id)
        return current_thread;
    // A deleted thread stays in threads until its host thread ends, but it left the object table
    return objects.find<ThreadState>(thread_id);
}

ThreadStateRef KernelState::create_thread(MemState &mem, const char *name, ThreadEntry entry, int init_priority, SceInt32 affinity_mask, int stack_size, SceUInt32 attr) {
#ifdef __SWITCH__
    host_threads.reap();
#endif
    const SceUID id = get_next_uid();
    const int new_core_num = corenum_allocator.new_corenum();
    if (new_core_num < 0)
        LOG_ERROR("Out of core number to allocate, use 0");
    const int core_num = std::max(new_core_num, 0);
    CPUStatePtr cpu = init_cpu(cpu_opt, id, static_cast<std::size_t>(core_num), mem);
    if (!cpu) {
        if (new_core_num >= 0)
            corenum_allocator.free_corenum(new_core_num);
        return nullptr;
    }
#ifdef VITA3K_NATIVE_CPU
    // A guest function the kernel calls returns to the native halt code, in ARM mode
    cpu->return_pc = halt_instruction.get();
#else
    // A guest function the kernel calls returns to the halt instruction, in Thumb mode
    cpu->return_pc = halt_instruction.get() | arm::THUMB_BIT;
#endif
    cpu->set_log_code(debugger.watch_code);
    cpu->set_log_mem(debugger.watch_memory);
    ThreadStateRef thread = Ref<ThreadState>::make(id, *this, mem, std::move(cpu), name, std::move(entry), init_priority, affinity_mask, stack_size, attr);
    // A stack size of 0 or no free memory leaves the thread without a stack or TLS
    if (!thread->stack.get() || !thread->tls.get()) {
        if (new_core_num >= 0)
            corenum_allocator.free_corenum(new_core_num);
        return nullptr;
    }

    {
        const std::lock_guard<std::mutex> lock(mutex);
        threads.emplace(thread->id, thread);
        objects.add(thread, thread->id);
        // A new thread starts with the debugger's hold every thread has, and sees the pause too
        thread->set_suspended(threads_suspended);
        if (process_exiting)
            thread->remove();
    }

    auto params = std::make_unique<ThreadParams>();
    params->kernel = this;
    params->thread = thread;
    SDL_Thread *host = nullptr;
    if (host_thread_stack_size) {
        const SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, reinterpret_cast<void *>(&thread_function));
        SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, thread->name);
        SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, params.get());
        SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, host_thread_stack_size);
        host = SDL_CreateThreadWithProperties(props);
        SDL_DestroyProperties(props);
    } else {
        host = SDL_CreateThread(&thread_function, thread->name, params.get());
    }
    if (!host) {
        LOG_ERROR("Could not create host thread for '{}' ({}): {}", name, id, SDL_GetError());
        const std::lock_guard<std::mutex> lock(mutex);
        threads.erase(id);
        objects.erase(id);
        if (new_core_num >= 0)
            corenum_allocator.free_corenum(new_core_num);
        thread_deleted_cond.notify_all();
        return nullptr;
    }
    params.release();
#ifdef __SWITCH__
    // libnx has no pthread_detach; join finished threads to release their resources.
    host_threads.add(host);
#else
    SDL_DetachThread(host);
#endif

    return thread;
}

Ptr<Ptr<void>> KernelState::get_thread_tls_addr(MemState &mem, SceUID thread_id, int key) {
    if (key < 0 || key >= SCE_KERNEL_TLS_KEY_COUNT)
        return Ptr<Ptr<void>>();
    const ThreadStateRef thread = get_thread(thread_id);
    if (!thread)
        return Ptr<Ptr<void>>();
    return thread->tls.get_ptr<Ptr<void>>() + key;
}

void KernelState::remove_threads() {
    // In UID order, finding the next thread with mutex held. A thread created meanwhile sees
    // process_exiting and deletes itself.
    SceUID last = std::numeric_limits<SceUID>::min();
    while (true) {
        ThreadStateRef thread;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            const auto it = threads.upper_bound(last);
            if (it == threads.end())
                return;
            last = it->first;
            thread = it->second;
        }
        thread->remove();
    }
}

void KernelState::request_process_exit(int res, std::optional<AppLaunchRequest> relaunch) {
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (std::exchange(process_exiting, true))
            return;
    }
    remove_threads();
    if (process_exit_callback)
        process_exit_callback(res, std::move(relaunch));
}

void KernelState::process_exit() {
    {
        const std::lock_guard<std::mutex> lock(mutex);
        process_exiting = true;
    }
    remove_threads();

    std::unique_lock<std::mutex> lock(mutex);
#ifdef __SWITCH__
    // A thread running the game's own code cannot be stopped from outside
    // (NativeCPU::request_stop): one that loops there without calling the system
    // (To LOVE-Ru Darkness's ULT runtime thread, busy all game long) kept this wait,
    // and the way back to the menu, going for good.
    if (threads_stuck && !thread_deleted_cond.wait_for(lock, std::chrono::seconds(5), [this] { return threads.empty(); })) {
        std::string names;
        for (const auto &[id, thread] : threads)
            names += fmt::format("{}\"{}\"", names.empty() ? "" : ", ", thread ? thread->name : std::string("?"));
        lock.unlock();
        threads_stuck(names);
        lock.lock();
    }
#endif
    thread_deleted_cond.wait(lock, [this] { return threads.empty(); });
    lock.unlock();
#ifdef __SWITCH__
    host_threads.reap(true);
#endif
}

SceUID KernelState::register_thread_event_handler(ThreadEventHandlerRef handler) {
    const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
    thread_event_handlers.push_back(*handler);
    return objects.add(std::move(handler), get_next_uid());
}

bool KernelState::unregister_thread_event_handler(ThreadEventHandler &handler) {
    const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
    if (!handler.kernel_link.linked())
        return false;
    handler.deleted = true;
    if (handler.runs == 0)
        thread_event_handlers.remove(handler);
    return true;
}

void KernelState::set_threads_paused(bool paused) {
    const std::lock_guard<std::mutex> lock(mutex);
    if (threads_paused == paused)
        return;
    // Set before the threads see it, so a thread that checks its holds meanwhile already sees it
    threads_paused = paused;
    for (auto &[_, thread] : threads)
        thread->pause_changed();
}

void KernelState::set_threads_suspended(bool suspended) {
    const std::lock_guard<std::mutex> lock(mutex);
    threads_suspended = suspended;
    for (auto &[_, thread] : threads)
        thread->set_suspended(suspended);
}

void KernelState::deinit(MemState &mem) {
    process_exit();
    timers.stop();
    threads.clear();

    {
        const std::lock_guard<std::mutex> lock(thread_event_handlers_mutex);
        while (!thread_event_handlers.empty())
            thread_event_handlers.remove(thread_event_handlers.front());
    }
    objects.clear();

    loaded_modules.clear();
    sysmodules.records = {};
    sysmodules.ids = {};
    sysmodules.internal_ids = {};

    {
        std::lock_guard<std::mutex> lock(export_nids_mutex);
        export_nids.clear();
        export_nids_by_lib.clear();
        export_nid_owners.clear();
        var_stubs.clear();
#ifdef VITA3K_NATIVE_CPU
        import_veneers.clear();
#endif
        libraries = nullptr;
        func_binding_infos.clear();
        var_binding_infos.clear();
        module_uid_by_nid.clear();
    }

    corenum_allocator.alloc.reset();
    corenum_allocator.alloc.set_maximum(0);

    obj_store.clear();

    tls_address = Ptr<const void>(0);
    tls_psize = 0;
    tls_msize = 0;

    codec_blocks.clear();

    halt_instruction = nullptr;

    process_param = nullptr;
    client_vtable = Ptr<void>(0);
    shellsvc_client = Ptr<Address>(0);
    libc_dso_handle_main = Ptr<void>(0);

    debugger.deinit();

    next_uid = 1;

    threads_paused = false;
    process_exiting = false;
}

void KernelModule::set_state(ModuleState new_state) {
    state = new_state;
    switch (new_state) {
    case ModuleState::loaded:
    case ModuleState::starting:
        info.state = SCE_KERNEL_MODULE_STATE_READY;
        break;
    case ModuleState::resident:
        info.state = SCE_KERNEL_MODULE_STATE_STARTED;
        break;
    default:
        info.state = SCE_KERNEL_MODULE_STATE_ENDED;
        break;
    }
}

std::optional<SceKernelModuleInfo> KernelState::find_module_by_addr(Address address) {
    const auto lock = std::lock_guard(mutex);
    for (auto &[_, mod] : loaded_modules) {
        for (auto &seg : mod->info.segments) {
            if (!seg.size)
                continue;
            if (seg.vaddr.address() <= address && address <= seg.vaddr.address() + seg.memsz) {
                return mod->info;
            }
        }
    }
    return std::nullopt;
}

bool KernelState::is_read_only_module_range(Address address, uint32_t size) {
    const auto lock = std::lock_guard(mutex);
    const uint64_t end = static_cast<uint64_t>(address) + size;
    for (const auto &[_, mod] : loaded_modules) {
        for (const auto &seg : mod->info.segments) {
            const uint64_t seg_start = seg.vaddr.address();
            if (address < seg_start + seg.memsz && seg_start < end && !(seg.perms & MODULE_SEGMENT_PERM_W))
                return true;
        }
    }
    return false;
}
