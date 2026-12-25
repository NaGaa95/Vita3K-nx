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

#include <kernel/types.h>
#include <module/bridge.h>
#include <util/types.h>

#include <expected>

struct CPUState;
struct EmuEnvState;
struct KernelModule;
struct KernelState;
struct ThreadState;

void init_libraries(EmuEnvState &emuenv);
void init_exported_vars(EmuEnvState &emuenv);
CallResult call_import(EmuEnvState &emuenv, CPUState &cpu, uint32_t nid, SceUID thread_id);
// Runs the most called functions of libkernel and GXM without leaving the translated code. Returns false without a
// change if the function isn't one of them, or if it has to enter the kernel.
bool call_light_import(ThreadState &thread, uint32_t nid);
bool call_light_gxm_import(CPUState &cpu, uint32_t nid);
// Whether call_import can run a function without leaving the translated code: it must not call the game or end the
// thread with the arguments in the registers
bool is_light_import(CPUState &cpu, uint32_t nid);
bool is_light_gxm_import(CPUState &cpu, uint32_t nid);

// Returns true if the NID has an HLE (C++) implementation in nids.inc.
// Used to determine if an LLE export should be overridden with HLE dispatch.
bool has_hle_implementation(uint32_t nid);

/**
 * \brief Loads a dynamic module into memory if it wasn't already loaded. If it was, find it and return it.
 * \param emuenv PlayStation Vita emulated environment
 * \param module_path Full path of module file (with device)
 * \return UID of the loaded module object or SCE_ERROR on failure
 */
SceUID load_module(EmuEnvState &emuenv, const std::string &module_path, uint16_t flags = 0);
int unload_module(EmuEnvState &emuenv, SceUID module_id);

// What a module's start or stop function returned, or the error that kept it from running or that
// its result gives
using ModuleStatus = std::expected<uint32_t, SceInt32>;

// Run a module's module_start or module_stop. They fail for a module in the wrong state, for a start
// or stop that can't run and for one that fails.
ModuleStatus start_module(EmuEnvState &emuenv, KernelModule &module, SceSize args = 0, Ptr<const void> argp = Ptr<const void>{});
ModuleStatus stop_module(EmuEnvState &emuenv, KernelModule &module, SceSize args = 0, Ptr<const void> argp = Ptr<const void>{});

// The module calls without the checks of the user syscalls. A load and start that fails to load
// leaves the status as it was, else the status is 0 unless the entry ran.
SceUID kernel_load_start_module(EmuEnvState &emuenv, const char *export_name, const char *path, SceSize args, Ptr<const void> argp, SceInt32 *status);
int kernel_start_module(EmuEnvState &emuenv, const char *export_name, SceUID module_id, SceSize args, Ptr<const void> argp, SceInt32 *status);
int kernel_stop_module(EmuEnvState &emuenv, const char *export_name, SceUID module_id, SceSize args, Ptr<const void> argp, SceInt32 *status);
int kernel_stop_unload_module(EmuEnvState &emuenv, const char *export_name, SceUID module_id, SceSize args, Ptr<const void> argp, SceInt32 *status);

// Load, unload and check a sysmodule id like sysmodule does, for an id the caller has checked. The
// loads and unloads return the error of the module that failed.
SceInt32 load_sys_module(EmuEnvState &emuenv, SceSysmoduleModuleId module_id);
SceInt32 unload_sys_module(EmuEnvState &emuenv, SceSysmoduleModuleId module_id);
bool is_sys_module_loaded(EmuEnvState &emuenv, SceSysmoduleModuleId module_id);
SceInt32 load_sys_module_internal_with_arg(EmuEnvState &emuenv, SceSysmoduleInternalModuleId module_id, SceSize args, Ptr<void> argp, int *retcode);
SceInt32 unload_sys_module_internal(EmuEnvState &emuenv, SceSysmoduleInternalModuleId module_id);
bool is_sys_module_internal_loaded(EmuEnvState &emuenv, SceSysmoduleInternalModuleId module_id);

void load_taihen_plugins_for_title(EmuEnvState &emuenv, const std::string &titleid);

// Guest code that calls the HLE function `nid` (callable like any function),
// in memory of its own; 0 when there is no memory.
Address create_hle_stub(MemState &mem, uint32_t nid, const char *name);
// True for the code create_hle_stub and the loader write for HLE calls.
bool is_hle_stub(const uint32_t *code);
Ptr<void> create_vtable(const std::vector<uint32_t> &nids, MemState &mem);
Ptr<void> get_client_vtable(KernelState &kernel, MemState &mem);

// The kernel plugins the emulator provides itself (kubridge, taiHEN, ioPlus):
// a module UID for a search by name, so homebrew that checks they are loaded
// runs; 0 for any other name.
SceUID builtin_kernel_module_uid(const char *module_name);

// Sets the app's Game part size and makes the system font blocks
void init_app_memory(EmuEnvState &emuenv);
