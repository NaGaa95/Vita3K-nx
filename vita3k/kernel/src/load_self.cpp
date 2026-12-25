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

#include <kernel/load_self.h>
#include <kernel/memory.h>
#include <kernel/pthread_compat.h>
#include <kernel/relocation.h>
#include <kernel/state.h>
#include <kernel/types.h>

#include <cpu/arm.h>
#include <cpu/native.h>
#include <mem/functions.h>
#include <nids/functions.h>
#include <util/align.h>
#ifdef __SWITCH__
#include <util/hash.h>
#endif
#include <util/fs.h>
#include <util/log.h>

#include <util/elf.h>
// clang-format off
#define SCE_ELF_DEFS_TARGET
#include <sce-elf-defs.h>
#undef SCE_ELF_DEFS_TARGET
// clang-format on
#include <miniz.h>
#include <self.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <vector>

static constexpr uint32_t NID_MODULE_STOP = 0x79F8E492;
static constexpr uint32_t NID_MODULE_EXIT = 0x913482A9;
static constexpr uint32_t NID_MODULE_START = 0x935CD196;
static constexpr uint32_t NID_MODULE_INFO = 0x6C2224BA;
static constexpr uint32_t NID_SYSLYB = 0x936c8a78;
static constexpr uint32_t NID_PROCESS_PARAM = 0x70FBA1E7;
static constexpr uint32_t NID_MODULE_START_THREAD_PARAM = 0x1A9822A4;
static constexpr uint32_t NID_MODULE_STOP_THREAD_PARAM = 0xD20886EB;

static constexpr bool LOG_MODULE_LOADING = false;

#ifdef __SWITCH__
static void fix_jak2_gui_lookup(KernelState &kernel, MemState &mem, Address base, uint32_t size) {
    constexpr uint32_t offset = 0x47B922;
    constexpr uint32_t length = 0x8CC;
    if (size < offset + length)
        return;
    const auto code = Ptr<uint8_t>(base + offset).get(mem);
    if (hex_string(sha256(code, length)) != "5b0f2144acd6364411b918f9ea3396b95024993e111371d4d60732dffdde9741") {
        LOG_INFO("[COMPAT] Jak II GUI lookup signature differs; executable unchanged");
        return;
    }

    // Return unknown for missing connections instead of dereferencing GOAL's #f.
    const std::pair<uint32_t, uint16_t> patches[] = {
        { 0x09C, 0xE043 },
        { 0x126, 0x2040 },
        { 0x128, 0xE009 },
        { 0x13C, 0xE789 },
    };
    for (const auto &[address, instruction] : patches)
        memcpy(code + address, &instruction, sizeof(instruction));
    kernel.invalidate_jit_cache(base + offset, length);
    LOG_INFO("[COMPAT] Jak II returns unknown for missing GUI connections");
}

static void fix_borderlands2_callback_publish(KernelState &kernel, MemState &mem, Address base, uint32_t size) {
    constexpr uint32_t offset = 0x801E6A;
    // Wwise grows the callback array before storing the element, so a reader walking it in
    // between finds a count of one over a slot that still holds pool garbage.
    constexpr uint8_t published_first[] = {
        0x0B, 0xF1, 0x04, 0x00, // ADD.W r0, r11, #4
        0xC8, 0xF8, 0x04, 0x00, // STR.W r0, [r8, #4]
        0xBB, 0xF1, 0x00, 0x0F, // CMP.W r11, #0
        0x04, 0xD0, //             BEQ   +8
        0x00, 0x99, //             LDR   r1, [sp]
        0x01, 0x20, //             MOVS  r0, #1
        0xCB, 0xF8, 0x00, 0x10, // STR.W r1, [r11]
        0x02, 0x90, //             STR   r0, [sp, #8]
    };
    // The same instructions, storing the element before the count that publishes it. The branch
    // keeps its encoding: it skips the store either way and still lands on the count update.
    constexpr uint8_t stored_first[] = {
        0xBB, 0xF1, 0x00, 0x0F, // CMP.W r11, #0
        0x04, 0xD0, //             BEQ   +8
        0x00, 0x99, //             LDR   r1, [sp]
        0xCB, 0xF8, 0x00, 0x10, // STR.W r1, [r11]
        0x01, 0x20, //             MOVS  r0, #1
        0x02, 0x90, //             STR   r0, [sp, #8]
        0x0B, 0xF1, 0x04, 0x00, // ADD.W r0, r11, #4
        0xC8, 0xF8, 0x04, 0x00, // STR.W r0, [r8, #4]
    };
    static_assert(sizeof(published_first) == sizeof(stored_first));
    if (size < offset + sizeof(published_first))
        return;
    const auto code = Ptr<uint8_t>(base + offset).get(mem);
    if (memcmp(code, published_first, sizeof(published_first)) != 0) {
        LOG_INFO("[COMPAT] Borderlands 2 callback publish signature differs; executable unchanged");
        return;
    }

    memcpy(code, stored_first, sizeof(stored_first));
    kernel.invalidate_jit_cache(base + offset, sizeof(stored_first));
    LOG_INFO("[COMPAT] Borderlands 2 stores a callback before publishing it");
}

static constexpr uint32_t UNCHARTED_JOB_DRAIN_CODE_SIZE = 44;

static void fix_uncharted_job_drain(KernelState &kernel, MemState &mem, Address base, uint32_t size, Address &storage) {
    if (size < 0x3869D4)
        return;
    const auto code = Ptr<uint8_t>(base).get(mem);
    if (hex_string(sha256(code + 0x38412E, 0x2A6)) != "716f900cc2f9ca39d6b4ac6d4cbd638e865ad5a92a07b2894a3c20d9f0812b98"
        || hex_string(sha256(code + 0x386722, 0x2B2)) != "a3a3365b331fbedcfe7540d73a1ad67de2c76ed4d86534f7a9260eb92bf54829") {
        LOG_INFO("[COMPAT] Uncharted job drain signature differs; executable unchanged");
        return;
    }

    // A branch reaches 16 MiB
    const Address address = allocate(mem, base, MiB(16), UNCHARTED_JOB_DRAIN_CODE_SIZE, 0, "Uncharted job drain");
    if (!address) {
        LOG_ERROR("[COMPAT] Cannot allocate Uncharted job drain code");
        return;
    }
    map_to_guest(mem, address, UNCHARTED_JOB_DRAIN_CODE_SIZE, MemPerm::ReadWrite);
    const Address call = base + 0x384284;
    const int64_t displacement = int64_t{ address } - call - 4;
    if ((displacement & 1) || displacement < -0x1000000 || displacement >= 0x1000000) {
        LOG_ERROR("[COMPAT] Uncharted job drain code is out of branch range");
        deallocate(mem, address);
        return;
    }

    // The drain removes the global link but leaves grouped jobs ready for workers.
    // Move that link to the active list before the executor releases the lock.
    const std::array<uint16_t, 20> claim = {
        0xB403, 0x6A48, 0xB150, 0x6C4A, 0x6C8B, 0x601A, 0x6053,
        0x3144, 0x303C, 0x6802, 0x6051, 0x600A, 0x6048, 0x6001,
        0x9901, 0x2002, 0x8108, 0xBC03, 0xF8DF, 0xF000
    };
    auto target = Ptr<uint8_t>(address).get(mem);
    memcpy(target, claim.data(), sizeof(claim));
    const Address executor = (base + 0x38412E) | 1;
    memcpy(target + sizeof(claim), &executor, sizeof(executor));

    const uint32_t immediate = static_cast<uint32_t>(displacement);
    const uint32_t sign = (immediate >> 24) & 1;
    const uint32_t j1 = 1 ^ ((immediate >> 23) & 1) ^ sign;
    const uint32_t j2 = 1 ^ ((immediate >> 22) & 1) ^ sign;
    const uint16_t branch[] = {
        static_cast<uint16_t>(0xF000 | (sign << 10) | ((immediate >> 12) & 0x3FF)),
        static_cast<uint16_t>(0xD000 | (j1 << 13) | (j2 << 11) | ((immediate >> 1) & 0x7FF))
    };
#ifdef VITA3K_NATIVE_CPU
    if (!set_guest_code_executable(mem, address, UNCHARTED_JOB_DRAIN_CODE_SIZE)) {
        LOG_ERROR("[COMPAT] Cannot make the Uncharted job drain code executable");
        deallocate(mem, address);
        return;
    }
#endif
    kernel.invalidate_jit_cache(address, UNCHARTED_JOB_DRAIN_CODE_SIZE);
    memcpy(Ptr<uint8_t>(call).get(mem), branch, sizeof(branch));
    kernel.invalidate_jit_cache(call, sizeof(branch));
    LOG_INFO("[COMPAT] Uncharted job drain claims grouped jobs before execution (call {}, code {})", log_hex(call), log_hex(address));
    storage = address;
}
#endif

// The name of the memory block of a module's segment
static constexpr std::string_view SEGMENT_BLOCK_NAME = "SceModuleMgrUserTextData";
// The bytes with no memory below and above a relocatable app's code. Vita3K takes one page each, the
// same on every run.
static constexpr SceSize CODE_EXTRA_SIZE = GUEST_PAGE_SIZE;

struct VarImportsHeader {
    uint32_t unk : 4; // Must be zero
    uint32_t reloc_data_size : 24; // Size of Relocation data in bytes, includes this header.
    uint32_t unk2 : 4; // Must be zero
};
static_assert(sizeof(VarImportsHeader) == sizeof(uint32_t));

// The fields of an import entry of either size
struct ImportEntry {
    uint32_t library_nid;
    Address library_name;
    uint16_t version;
    uint16_t attr;
    size_t func_count;
    const uint32_t *func_nids;
    const Ptr<uint32_t> *func_entries;
    size_t var_count;
    const uint32_t *var_nids;
    const Ptr<uint32_t> *var_entries;
};

static ImportEntry read_import(const MemState &mem, const sce_module_imports_raw &imports) {
    assert(imports.num_syms_tls_vars == 0);
    ImportEntry entry{ 0, 0, imports.version, imports.flags, imports.num_syms_funcs, nullptr, nullptr, imports.num_syms_vars, nullptr, nullptr };
    if (imports.size == 0x24) {
        const auto &short_imports = reinterpret_cast<const sce_module_imports_short_raw &>(imports);
        entry.library_nid = short_imports.library_nid;
        entry.library_name = short_imports.library_name;
        entry.func_nids = Ptr<const uint32_t>(short_imports.func_nid_table).get(mem);
        entry.func_entries = Ptr<Ptr<uint32_t>>(short_imports.func_entry_table).get(mem);
        entry.var_nids = Ptr<const uint32_t>(short_imports.var_nid_table).get(mem);
        entry.var_entries = Ptr<Ptr<uint32_t>>(short_imports.var_entry_table).get(mem);
    } else if (imports.size == 0x34) {
        entry.library_nid = imports.library_nid;
        entry.library_name = imports.library_name;
        entry.func_nids = Ptr<const uint32_t>(imports.func_nid_table).get(mem);
        entry.func_entries = Ptr<Ptr<uint32_t>>(imports.func_entry_table).get(mem);
        entry.var_nids = Ptr<const uint32_t>(imports.var_nid_table).get(mem);
        entry.var_entries = Ptr<Ptr<uint32_t>>(imports.var_entry_table).get(mem);
    } else
        entry.func_count = entry.var_count = 0;
    return entry;
}

static const sce_module_imports_raw *next_import(const sce_module_imports_raw *imports) {
    return reinterpret_cast<const sce_module_imports_raw *>(reinterpret_cast<const uint8_t *>(imports) + imports->size);
}

static const sce_module_info_raw &module_info_of(const MemState &mem, const KernelModule &module) {
    return *reinterpret_cast<const sce_module_info_raw *>(module.info_segment_address.get(mem) + module.info_offset);
}

// The reference table of a variable import, after its header
static void var_references(const MemState &mem, Ptr<uint32_t> entry, void *&references, uint32_t &size) {
    VarImportsHeader *const var_reloc_header = entry.cast<VarImportsHeader>().get(mem);
    references = static_cast<void *>(var_reloc_header + 1);
    size = (var_reloc_header->reloc_data_size > sizeof(VarImportsHeader)) ? (var_reloc_header->reloc_data_size - sizeof(VarImportsHeader)) : 0;
}

// The stub word every import of a variable that no library exports points at
static Address var_stub(KernelState &kernel, MemState &mem, uint32_t nid) {
    if (const auto it = kernel.var_stubs.find(nid); it != kernel.var_stubs.end())
        return it->second;
    constexpr uint32_t STUB_SYMVAL = 0xDEADBEEF;
    LOG_DEBUG("\tNID NOT FOUND {} ({}), setting to stub value {}", log_hex(nid), import_name(nid), log_hex(STUB_SYMVAL));
    const std::string alloc_name = fmt::format("Stub var import reloc symval, NID {} ({})", log_hex(nid), import_name(nid));
    const Ptr<uint32_t> stub(alloc(mem, 4, alloc_name));
    *stub.get(mem) = STUB_SYMVAL;
    kernel.var_stubs.emplace(nid, stub.address());
    return stub.address();
}

static bool load_var_imports(const ImportEntry &import, const SegmentInfosForReloc &segments, KernelState &kernel, MemState &mem, const KernelModule &module) {
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    for (size_t i = 0; i < import.var_count; ++i) {
        const uint32_t nid = import.var_nids[i];
        const Ptr<uint32_t> entry = import.var_entries[i];

        if (kernel.debugger.log_imports) {
            const char *const name = import_name(nid);
            LOG_DEBUG("\tNID {} ({}). entry: {}, *entry: {}", log_hex(nid), name, entry, log_hex(*entry.get(mem)));
        }

        void *references;
        uint32_t reloc_size;
        var_references(mem, entry, references, reloc_size);

        kernel.var_binding_infos.emplace(nid, VarBindingInfo{ references, reloc_size, &module });
        const ExportNids::iterator export_address_it = kernel.export_nids.find(nid);
        const Address export_address = export_address_it != kernel.export_nids.end() ? export_address_it->second : var_stub(kernel, mem, nid);

        if (reloc_size)
            if (!relocate(references, reloc_size, segments, mem, true, export_address))
                return false;
    }

    return true;
}

static void unload_var_imports(const ImportEntry &import, KernelState &kernel, const MemState &mem, const KernelModule &module) {
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    for (size_t i = 0; i < import.var_count; ++i) {
        void *references;
        uint32_t reloc_size;
        var_references(mem, import.var_entries[i], references, reloc_size);
        auto range = kernel.var_binding_infos.equal_range(import.var_nids[i]);
        for (auto it = range.first; it != range.second; ++it) {
            if (it->second.entries == references && it->second.module == &module) {
                kernel.var_binding_infos.erase(it);
                break;
            }
        }
    }
}

static std::array<uint32_t, 3> make_stub(const KernelState &kernel, uint32_t nid, Address address) {
#ifdef VITA3K_NATIVE_CPU
    // Native execution: a stub is always a branch, an svc would reach the Switch's kernel
    if (!address) {
        const auto veneer = kernel.import_veneers.find(nid);
        address = veneer != kernel.import_veneers.end() ? veneer->second : 0;
    }
#else
    if (!address) {
        return {
            arm::ARM_SVC, // Call our interrupt hook.
            arm::ARM_MOV_PC_LR, // Return to the caller.
            nid // Our interrupt hook will read this.
        };
    }
#endif
    return {
        arm::encode_arm_inst(arm::Instruction::MOVW, static_cast<uint16_t>(address), arm::REG_IP),
        arm::encode_arm_inst(arm::Instruction::MOVT, static_cast<uint16_t>(address >> 16), arm::REG_IP),
        arm::encode_arm_inst(arm::Instruction::BRANCH, 0, arm::REG_IP)
    };
}

// A stub that no library is linked to calls the HLE function of its NID
static bool is_unlinked(const KernelState &kernel, const uint32_t *stub, uint32_t nid) {
    const auto unlinked = make_stub(kernel, nid, 0);
    return memcmp(stub, unlinked.data(), sizeof(unlinked)) == 0;
}

// Points an import stub at a function, or at the HLE function of its NID for address 0
static void write_stub(const KernelState &kernel, MemState &mem, Address stub_address, uint32_t nid, Address address) {
    uint32_t *const current = Ptr<uint32_t>(stub_address).get(mem);
    const auto stub = make_stub(kernel, nid, address);
#ifdef VITA3K_NATIVE_CPU
    // The code around it can already run
    if (memcmp(current, stub.data(), sizeof(stub)) != 0 && !write_guest_code(mem, stub_address, stub.data(), sizeof(stub)))
        LOG_ERROR("Could not point the import stub at {} to {}", log_hex(stub_address), log_hex(address));
#else
    memcpy(current, stub.data(), sizeof(stub));
#endif
}

#ifdef VITA3K_NATIVE_CPU
// Makes the code that calls the HLE functions of an import entry, one for each NID
static bool make_import_veneers(KernelState &kernel, MemState &mem, const ImportEntry &import) {
    std::vector<uint32_t> nids;
    for (size_t i = 0; i < import.func_count; ++i) {
        if (!kernel.import_veneers.contains(import.func_nids[i]))
            nids.push_back(import.func_nids[i]);
    }
    if (nids.empty())
        return true;
    uint32_t size = 0;
    for (const uint32_t nid : nids)
        size += static_cast<uint32_t>(native_import_code(nid).size_bytes() + NATIVE_IMPORT_VENEER_SIZE);
    const Address veneers = alloc(mem, size, "native import veneers");
    if (!veneers) {
        LOG_CRITICAL("Could not allocate {} import veneers", nids.size());
        return false;
    }
    Address address = veneers;
    for (const uint32_t nid : nids) {
        const std::span<const uint32_t> code = native_import_code(nid);
        native_make_import_veneer(std::ranges::copy(code, Ptr<uint32_t>(address).get(mem)).out, nid);
        kernel.import_veneers.emplace(nid, address);
        address += static_cast<Address>(code.size_bytes() + NATIVE_IMPORT_VENEER_SIZE);
    }
    return set_guest_code_executable(mem, veneers, size);
}
#endif

static bool same_name(const MemState &mem, Address name, Address other) {
    if (!name || !other)
        return name == other;
    return strncmp(Ptr<const char>(name).get(mem), Ptr<const char>(other).get(mem), 256) == 0;
}

static const sce_module_exports_raw &entry_of(const MemState &mem, const ExportLibrary &library) {
    return *Ptr<const sce_module_exports_raw>(library.entry).get(mem);
}

// The library an import links to: the first library of the list with its NID and name that isn't
// NOLINK_EXPORT, if its version isn't below the import's
static const ExportLibrary *find_library(const KernelState &kernel, const MemState &mem, uint32_t library_nid, Address library_name, uint16_t version) {
    for (const ExportLibrary *library = kernel.libraries; library; library = library->next) {
        const sce_module_exports_raw &entry = entry_of(mem, *library);
        if ((entry.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT) || entry.library_nid != library_nid || !same_name(mem, entry.library_name, library_name))
            continue;
        return entry.version >= version ? library : nullptr;
    }
    return nullptr;
}

// Links a stub to the library the lookup finds for its import, or to the HLE function. An import
// of no library in the list falls back to an export that no library owns.
static void link_stub(KernelState &kernel, MemState &mem, uint32_t nid, FuncBindingInfo &import) {
    import.library = find_library(kernel, mem, import.library_nid, import.library_name, import.version);
    Address address = 0;
    if (import.library) {
        const auto it = kernel.export_nids_by_lib.find(lib_export_key(import.library_nid, nid));
        address = it != kernel.export_nids_by_lib.end() ? it->second : 0;
    } else if (const auto it = kernel.export_nids.find(nid); it != kernel.export_nids.end() && !kernel.export_nid_owners.contains(nid))
        address = it->second;
    write_stub(kernel, mem, import.entry_address, nid, address);
    kernel.invalidate_jit_cache(import.entry_address, 3 * sizeof(uint32_t));
}

// Gives each function stub the HLE form until the start links it, and relocates the uses of the
// stubs' addresses
static bool load_func_imports(const ImportEntry &import, const SegmentInfosForReloc &segments, KernelState &kernel, MemState &mem) {
#ifdef VITA3K_NATIVE_CPU
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    if (!make_import_veneers(kernel, mem, import))
        return false;
#endif
    for (size_t i = 0; i < import.func_count; ++i) {
        const uint32_t nid = import.func_nids[i];
        const Ptr<uint32_t> entry = import.func_entries[i];

        if (kernel.debugger.log_imports) {
            const char *const name = import_name(nid);
            LOG_DEBUG("\tNID {} ({}) at {}", log_hex(nid), name, log_hex(entry.address()));
        }

#ifdef __SWITCH__
        // Diagnostic: a corrupt/overrun func-entry table points into an uncommitted
        // guest page, which on Horizon is a hard fault (no lazy-commit handler). Log
        // the full context and skip rather than crash, so one run reveals whether it
        // is a single bad entry or a count overrun (large i).
        if (!is_valid_addr_len(mem, entry.address(), 12)) {
            LOG_CRITICAL("[switch] Bad func import entry i={}/{} nid={} entry_addr={} — uncommitted, skipping",
                i, import.func_count, log_hex(nid), log_hex(entry.address()));
            continue;
        }
#endif
        uint32_t *const stub = entry.get(mem);
        write_stub(kernel, mem, entry.address(), nid, 0);
        if (stub[3]) { // if function's associated reftable exists
            void *references;
            uint32_t reloc_size;
            var_references(mem, Ptr<uint32_t>(stub[3]), references, reloc_size);
            if (reloc_size && !relocate(references, reloc_size, segments, mem, true, entry.address()))
                return false;
        }
    }
    return true;
}

static bool load_imports(const KernelModule &kernel_module, const sce_module_info_raw &module, Ptr<const void> segment_address, const SegmentInfosForReloc &segments, KernelState &kernel, MemState &mem, bool is_unload = false) {
    const uint8_t *const base = segment_address.cast<const uint8_t>().get(mem);
    const auto *const imports_end = reinterpret_cast<const sce_module_imports_raw *>(base + module.import_end);
    for (const auto *imports = reinterpret_cast<const sce_module_imports_raw *>(base + module.import_top); imports < imports_end; imports = next_import(imports)) {
        const ImportEntry import = read_import(mem, *imports);
        if (kernel.debugger.log_imports)
            LOG_INFO("Loading imports from {}", Ptr<const char>(import.library_name).get(mem));
        if (is_unload) {
            unload_var_imports(import, kernel, mem, kernel_module);
            continue;
        }
        if (!load_func_imports(import, segments, kernel, mem) || !load_var_imports(import, segments, kernel, mem, kernel_module))
            return false;
    }
    return true;
}

// The stubs of the module's function imports of this NID
static std::vector<Address> func_import_stubs(const MemState &mem, const sce_module_info_raw &module, Ptr<const void> segment_address, uint32_t nid) {
    std::vector<Address> stubs;
    const uint8_t *const base = segment_address.cast<const uint8_t>().get(mem);
    const auto *const imports_end = reinterpret_cast<const sce_module_imports_raw *>(base + module.import_end);
    for (const auto *imports = reinterpret_cast<const sce_module_imports_raw *>(base + module.import_top); imports < imports_end; imports = next_import(imports)) {
        const ImportEntry import = read_import(mem, *imports);
        for (size_t i = 0; i < import.func_count; ++i) {
            if (import.func_nids[i] == nid)
                stubs.push_back(import.func_entries[i].address());
        }
    }
    return stubs;
}

// Links each function stub of the module to the library the lookup finds for it, or unlinks it.
// The importers of the list are those of linked modules. The main module's imports are all weak.
static void link_imports(KernelState &kernel, MemState &mem, const KernelModule &module, bool link) {
    if (!module.info_segment_address)
        return;
    const sce_module_info_raw &info = module_info_of(mem, module);
    const uint8_t *const base = module.info_segment_address.get(mem);
    const auto *const imports_end = reinterpret_cast<const sce_module_imports_raw *>(base + info.import_end);
    for (const auto *imports = reinterpret_cast<const sce_module_imports_raw *>(base + info.import_top); imports < imports_end; imports = next_import(imports)) {
        ImportEntry import = read_import(mem, *imports);
        if (module.flags & SCE_KERNEL_MODULE_FLAG_MAIN)
            import.attr |= SCE_KERNEL_IMPORT_ATTR_WEAK_IMPORT;
        for (size_t i = 0; i < import.func_count; ++i) {
            const uint32_t nid = import.func_nids[i];
            const Address stub_address = import.func_entries[i].address();
#ifdef __SWITCH__
            // load_func_imports logged and skipped this entry
            if (!is_valid_addr_len(mem, stub_address, 12))
                continue;
#endif
            if (link) {
                const auto it = kernel.func_binding_infos.emplace(nid, FuncBindingInfo{ stub_address, import.library_nid, import.library_name, import.version, import.attr, nullptr });
                link_stub(kernel, mem, nid, it->second);
                continue;
            }
            const auto range = kernel.func_binding_infos.equal_range(nid);
            for (auto it = range.first; it != range.second; ++it) {
                if (it->second.entry_address == stub_address) {
                    kernel.func_binding_infos.erase(it);
                    break;
                }
            }
            write_stub(kernel, mem, stub_address, nid, 0);
            kernel.invalidate_jit_cache(stub_address, 3 * sizeof(uint32_t));
        }
    }
}

static bool is_entry_nid(uint32_t nid) {
    return nid == NID_MODULE_START || nid == NID_MODULE_STOP || nid == NID_MODULE_EXIT;
}

static bool is_parameter_nid(uint32_t nid) {
    return nid == NID_PROCESS_PARAM || nid == NID_MODULE_INFO || nid == NID_SYSLYB || nid == NID_MODULE_START_THREAD_PARAM || nid == NID_MODULE_STOP_THREAD_PARAM;
}

// Drops the compiled code of rewritten words, those near each other at once
static void invalidate_words(KernelState &kernel, std::vector<Address> &words) {
    std::ranges::sort(words);
    for (size_t first = 0; first < words.size();) {
        size_t last = first;
        while (last + 1 < words.size() && words[last + 1] - words[last] <= KiB(1))
            last++;
        kernel.invalidate_jit_cache(words[first], words[last] + sizeof(uint32_t) - words[first]);
        first = last + 1;
    }
}

// Relocates the references of every module that imports a variable to a new address
static void relocate_var_imports(KernelState &kernel, MemState &mem, uint32_t nid, Address address) {
    auto range = kernel.var_binding_infos.equal_range(nid);
    for (auto it = range.first; it != range.second; ++it) {
        const VarBindingInfo &var_binding_info = it->second;
        if (var_binding_info.size == 0)
            continue;

        SegmentInfosForReloc seg;
        for (int k = 0; k < MODULE_INFO_NUM_SEGMENTS; k++) {
            const auto &segment = var_binding_info.module->info.segments[k];
            if (segment.size > 0) {
                seg[k] = { segment.vaddr.address(), 0, segment.memsz }; // p_vaddr is not used in variable relocations
            }
        }

        if (!seg.empty()) {
            std::vector<Address> patched;
            if (!relocate(var_binding_info.entries, var_binding_info.size, seg, mem, true, address, &patched)) {
                LOG_ERROR("Failed to relocate late binding info");
            }
            // The address is often part of instructions that can have run already
            invalidate_words(kernel, patched);
        }
    }
}

// Writes a library's functions and variables to the export tables
static void publish_library(KernelState &kernel, MemState &mem, const sce_module_exports_raw &entry) {
    const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
    const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
    if (kernel.debugger.log_exports)
        LOG_INFO("Loading exports from {}", entry.library_name ? Ptr<const char>(entry.library_name).get(mem) : "unknown");
    for (size_t i = 0; i < entry.num_syms_funcs + entry.num_syms_vars; ++i) {
        const uint32_t nid = nids[i];
        const Address address = entries[i].address();
        if (is_entry_nid(nid) || is_parameter_nid(nid))
            continue;
        if (kernel.debugger.log_exports)
            LOG_DEBUG("\tNID {} ({}) at {}", log_hex(nid), import_name(nid), log_hex(address));

        if (i < entry.num_syms_funcs) {
            // Only the library that actually took the plain NID entry may drop it again.
            if (kernel.export_nids.emplace(nid, address).second)
                kernel.export_nid_owners.insert_or_assign(nid, entry.library_nid);
            kernel.export_nids_by_lib.insert_or_assign(lib_export_key(entry.library_nid, nid), address);
            continue;
        }

        // The library that took a variable first keeps it, and the export replaces the stub word
        if (!kernel.export_nid_owners.emplace(nid, entry.library_nid).second)
            continue;
        kernel.export_nids[nid] = address;
        relocate_var_imports(kernel, mem, nid, address);
        if (const auto it = kernel.var_stubs.find(nid); it != kernel.var_stubs.end()) {
            deallocate(mem, it->second);
            kernel.var_stubs.erase(it);
        }
    }
}

// Takes a library's functions and variables out of the export tables, its variables become stub words
static void withdraw_library(KernelState &kernel, MemState &mem, const sce_module_exports_raw &entry) {
    const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
    const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
    for (size_t i = 0; i < entry.num_syms_funcs + entry.num_syms_vars; ++i) {
        const uint32_t nid = nids[i];
        if (is_entry_nid(nid) || is_parameter_nid(nid))
            continue;

        if (i < entry.num_syms_funcs) {
            // taiHEN may have moved the library key to a hook since, which stays
            if (const auto it = kernel.export_nids_by_lib.find(lib_export_key(entry.library_nid, nid)); it != kernel.export_nids_by_lib.end() && it->second == entries[i].address())
                kernel.export_nids_by_lib.erase(it);
            // Redirects move the address but not the ownership, so only the owner may drop the plain entry.
            if (const auto it = kernel.export_nid_owners.find(nid); it != kernel.export_nid_owners.end() && it->second == entry.library_nid) {
                kernel.export_nids.erase(nid);
                kernel.export_nid_owners.erase(it);
            }
            continue;
        }

        const auto owner = kernel.export_nid_owners.find(nid);
        if (owner == kernel.export_nid_owners.end() || owner->second != entry.library_nid)
            continue;
        kernel.export_nid_owners.erase(owner);
        kernel.export_nids.erase(nid);
        relocate_var_imports(kernel, mem, nid, var_stub(kernel, mem, nid));
    }
}

// Links the unlinked stubs of a library's importers to it, those of a version up to the library's
static void link_unlinked_imports(KernelState &kernel, MemState &mem, const ExportLibrary &library) {
    const sce_module_exports_raw &entry = entry_of(mem, library);
    const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
    const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
    for (size_t i = 0; i < entry.num_syms_funcs; ++i) {
        const auto range = kernel.func_binding_infos.equal_range(nids[i]);
        for (auto it = range.first; it != range.second; ++it) {
            FuncBindingInfo &import = it->second;
            const uint32_t *const stub = Ptr<uint32_t>(import.entry_address).get(mem);
            if (import.library_nid != entry.library_nid || import.version > entry.version || !is_unlinked(kernel, stub, nids[i]) || !same_name(mem, import.library_name, entry.library_name))
                continue;
            import.library = &library;
            write_stub(kernel, mem, import.entry_address, nids[i], entries[i].address());
            kernel.invalidate_jit_cache(import.entry_address, 3 * sizeof(uint32_t));
        }
    }
}

// Adds a library to the list. A library of the same NID and name gets hidden by a NOLINK_EXPORT
// library if it is one too, or else by a library of a higher version.
static int register_library(KernelState &kernel, MemState &mem, ExportLibrary &library) {
    if (library.registered)
        return SCE_KERNEL_ERROR_MODULEMGR_OLD_LIB;
    const sce_module_exports_raw &entry = entry_of(mem, library);
    if ((entry.flags & SCE_KERNEL_EXPORT_ATTR_SYSLIB) || !(entry.flags & SCE_KERNEL_EXPORT_ATTR_AUTO_EXPORT))
        return 0;

    ExportLibrary **link = &kernel.libraries;
    while (*link && !(entry_of(mem, **link).library_nid == entry.library_nid && same_name(mem, entry_of(mem, **link).library_name, entry.library_name)))
        link = &(*link)->next;
    if (*link) {
        const sce_module_exports_raw &old = entry_of(mem, **link);
        const bool nolink = entry.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT;
        if (nolink != bool(old.flags & SCE_KERNEL_EXPORT_ATTR_NOLINK_EXPORT) || (!nolink && entry.version <= old.version))
            return SCE_KERNEL_ERROR_MODULEMGR_OLD_LIB;
        // The importers linked to the older library stay linked to it
        withdraw_library(kernel, mem, old);
        library.older = *link;
        *link = (*link)->next;
    }
    library.next = kernel.libraries;
    kernel.libraries = &library;
    library.registered = true;
    publish_library(kernel, mem, entry);
    link_unlinked_imports(kernel, mem, library);
    return 0;
}

// Takes a library out of the list, or out of the older libraries one of the list hides. Returns
// whether it was in the list itself.
static bool remove_library(KernelState &kernel, ExportLibrary &library) {
    for (ExportLibrary **link = &kernel.libraries; *link; link = &(*link)->next) {
        if (*link == &library) {
            if (library.older) {
                library.older->next = library.next;
                *link = library.older;
            } else
                *link = library.next;
            return true;
        }
        for (ExportLibrary **hidden = &(*link)->older; *hidden; hidden = &(*hidden)->older) {
            if (*hidden == &library) {
                *hidden = library.older;
                return false;
            }
        }
    }
    return false;
}

// Removes a library from the list, an older one it hid comes back. Each stub linked to it calls the
// HLE function until the lookup finds another library for it. A forced removal skips the check for
// strong imports.
static int unregister_library(KernelState &kernel, MemState &mem, ExportLibrary &library, bool forced) {
    const sce_module_exports_raw &entry = entry_of(mem, library);
    if (!library.registered)
        return (entry.flags & SCE_KERNEL_EXPORT_ATTR_SYSLIB) ? 0 : SCE_KERNEL_ERROR_LIBRARYDB_NO_LIB;
    // An import linked to the library counts even for a function the library doesn't export
    for (const auto &[nid, import] : kernel.func_binding_infos) {
        if (!forced && import.library == &library && !(import.attr & SCE_KERNEL_IMPORT_ATTR_WEAK_IMPORT))
            return SCE_KERNEL_ERROR_MODULEMGR_IN_USE;
    }

    ExportLibrary *const older = library.older;
    if (remove_library(kernel, library)) {
        withdraw_library(kernel, mem, entry);
        if (older)
            publish_library(kernel, mem, entry_of(mem, *older));
    }
    library.next = nullptr;
    library.older = nullptr;
    library.registered = false;

    for (auto &[nid, import] : kernel.func_binding_infos) {
        if (import.library == &library)
            link_stub(kernel, mem, nid, import);
    }
    return 0;
}

int link_module(KernelState &kernel, MemState &mem, KernelModule &module) {
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    link_imports(kernel, mem, module, true);
    for (ExportLibrary &library : module.libraries) {
        if (const int error = register_library(kernel, mem, library); error < 0) {
            link_imports(kernel, mem, module, false);
            return error;
        }
    }
    return 0;
}

int unlink_module(KernelState &kernel, MemState &mem, KernelModule &module, bool forced) {
    const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
    link_imports(kernel, mem, module, false);
    for (ExportLibrary &library : module.libraries) {
        if (const int error = unregister_library(kernel, mem, library, forced); error < 0) {
            if (!forced)
                link_imports(kernel, mem, module, true);
            return error;
        }
    }
    return 0;
}

ExportFunctions export_functions(const MemState &mem, const ExportLibrary &library) {
    const sce_module_exports_raw &entry = entry_of(mem, library);
    return { Ptr<const uint32_t>(entry.nid_table).get(mem), Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem), entry.num_syms_funcs };
}

uint32_t module_nid(const MemState &mem, const KernelModule &module) {
    return module_info_of(mem, module).module_nid;
}

Address find_module_export(const MemState &mem, const KernelModule &module, uint32_t nid) {
    for (const ExportLibrary &library : module.libraries) {
        const sce_module_exports_raw &entry = entry_of(mem, library);
        const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
        const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
        for (size_t i = 0; i < entry.num_syms_funcs + entry.num_syms_vars; ++i) {
            if (nids[i] == nid)
                return entries[i].address();
        }
    }
    return 0;
}

std::vector<Address> find_module_imports(const MemState &mem, const KernelModule &module, uint32_t nid) {
    if (!module.info_segment_address)
        return {};
    return func_import_stubs(mem, module_info_of(mem, module), module.info_segment_address, nid);
}

// Keeps a record of each export library, which the start registers, and reads the entry points and
// parameters from them
static void load_exports(KernelModule &kernel_module, const sce_module_info_raw &module, Ptr<const void> segment_address, KernelState &kernel, MemState &mem) {
    for (Address address = segment_address.address() + module.export_top; address < segment_address.address() + module.export_end; address += entry_of(mem, kernel_module.libraries.back()).size) {
        kernel_module.libraries.push_back({ address, nullptr, nullptr, false });
        const sce_module_exports_raw &entry = entry_of(mem, kernel_module.libraries.back());
        const uint32_t *const nids = Ptr<const uint32_t>(entry.nid_table).get(mem);
        const Ptr<uint32_t> *const entries = Ptr<Ptr<uint32_t>>(entry.entry_table).get(mem);
        for (size_t i = 0; i < entry.num_syms_funcs + entry.num_syms_vars; ++i) {
            const uint32_t nid = nids[i];
            const Ptr<uint32_t> export_entry = entries[i];
            if (nid == NID_MODULE_START)
                kernel_module.info.start_entry = export_entry;
            else if (nid == NID_MODULE_STOP)
                kernel_module.info.stop_entry = export_entry;
            else if (nid == NID_MODULE_EXIT)
                kernel_module.info.exit_entry = export_entry;
            else if (nid == NID_MODULE_START_THREAD_PARAM)
                kernel_module.start_thread_param = export_entry.address();
            else if (nid == NID_MODULE_STOP_THREAD_PARAM)
                kernel_module.stop_thread_param = export_entry.address();
            else if (nid == NID_PROCESS_PARAM) {
                // The process parameters also add the libc parameter export
                const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
                if (!kernel.process_param)
                    kernel.load_process_param(mem, export_entry);
            }
        }
    }
}

/**
 * \return Negative on failure
 */
SceUID load_self(KernelState &kernel, MemState &mem, const void *self, const std::string &self_path, const fs::path &dump_path, uint16_t flags) {
    const uint8_t *const image_bytes = static_cast<const uint8_t *>(self);
    const SCE_header &self_header = *static_cast<const SCE_header *>(self);

    constexpr uint32_t SCE_MAGIC = 0x00454353; // "SCE\0"
    const bool is_self = (self_header.magic == SCE_MAGIC);

    if (is_self) {
        // assumes little endian host
        if (self_header.version != 3) {
            LOG_CRITICAL("SELF {} version {} is not supported.", self_path, self_header.version);
            return -1;
        }

        if (self_header.header_type != 1) {
            LOG_CRITICAL("SELF {} header type {} is not supported.", self_path, self_header.header_type);
            return -1;
        }

        if (self_path == "app0:sce_module/steroid.suprx") {
            LOG_CRITICAL("You're trying to load a vitamin dump. It is not supported.");
            return -1;
        }
    }

    const uint8_t *const elf_bytes = is_self ? (image_bytes + self_header.elf_offset) : image_bytes;
    const Elf32_Ehdr &elf = *reinterpret_cast<const Elf32_Ehdr *>(elf_bytes);
    const uint32_t module_info_offset = elf.e_entry & 0x3fffffff;
    const Elf32_Phdr *const segments = is_self
        ? reinterpret_cast<const Elf32_Phdr *>(image_bytes + self_header.phdr_offset)
        : reinterpret_cast<const Elf32_Phdr *>(elf_bytes + elf.e_phoff);
    const segment_info *const seg_infos = is_self
        ? reinterpret_cast<const segment_info *>(image_bytes + self_header.section_info_offset)
        : nullptr;

    // Verify ELF header is correct
    if (!EHDR_HAS_VALID_MAGIC(elf)) {
        LOG_CRITICAL("Cannot load file {}: invalid ELF magic.", self_path);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    if (elf.e_ident[EI_CLASS] != ELFCLASS32) {
        LOG_CRITICAL("Cannot load ELF {}: unexpected EI_CLASS {}.", self_path, elf.e_ident[EI_CLASS]);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    if (elf.e_ident[EI_DATA] != ELFDATA2LSB) {
        LOG_CRITICAL("Cannot load ELF {}: unexpected EI_DATA {}.", self_path, elf.e_ident[EI_DATA]);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    if (elf.e_ident[EI_VERSION] != EV_CURRENT) {
        LOG_CRITICAL("Cannot load ELF {}: invalid EI_VERSION {}.", self_path, elf.e_ident[EI_VERSION]);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    if (elf.e_machine != EM_ARM) {
        LOG_CRITICAL("Cannot load ELF {}: unexpected e_machine {}.", self_path, elf.e_machine);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    // log elf header
    LOG_TRACE("ELF Header: e_type: {}, e_machine: {}, e_version: {}, e_entry: {}, e_phoff: {}, e_shoff: {}, e_flags: {}, e_ehsize: {}, e_phentsize: {}, e_phnum: {}, e_shentsize: {}, e_shnum: {}, e_shstrndx: {}",
        log_hex(elf.e_type), log_hex(elf.e_machine), log_hex(elf.e_version), log_hex(elf.e_entry), log_hex(elf.e_phoff), log_hex(elf.e_shoff), log_hex(elf.e_flags), log_hex(elf.e_ehsize), log_hex(elf.e_phentsize), log_hex(elf.e_phnum), log_hex(elf.e_shentsize), log_hex(elf.e_shnum), log_hex(elf.e_shstrndx));

    bool isRelocatable;
    if (elf.e_type == ET_SCE_EXEC) {
        isRelocatable = false;
    } else if (elf.e_type == ET_SCE_RELEXEC) {
        isRelocatable = true;
    } else if (elf.e_type == ET_SCE_PSP2RELEXEC) {
        LOG_CRITICAL("Cannot load ELF {}: ET_SCE_PSP2RELEXEC is not supported.", self_path);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    } else {
        LOG_CRITICAL("Cannot load ELF {}: unexpected e_type {}.", self_path, elf.e_type);
        return SCE_KERNEL_ERROR_ILLEGAL_ELF_HEADER;
    }

    // TODO: is OSABI always 0?
    // TODO: is ABI_VERSION always 0?

    if (is_self) {
        LOG_DEBUG_IF(LOG_MODULE_LOADING, "Loading SELF at {}... (ELF type: {}, self_filesize: {}, self_offset: {}, module_info_offset: {})", self_path, log_hex(elf.e_type), log_hex(self_header.self_filesize), log_hex(self_header.self_offset), log_hex(module_info_offset));
    } else {
        LOG_DEBUG_IF(LOG_MODULE_LOADING, "Loading ELF at {}... (ELF type: {}, module_info_offset: {})", self_path, log_hex(elf.e_type), log_hex(module_info_offset));
    }

    auto get_seg_header_string = [](uint32_t p_type) {
        if (p_type == PT_NULL) {
            return "NULL";
        } else if (p_type == PT_LOAD) {
            return "LOAD";
        } else if (p_type == PT_SCE_COMMENT) {
            return "SCE Comment";
        } else if (p_type == PT_SCE_VERSION) {
            return "SCE Version";
        } else if ((PT_LOOS <= p_type) && (p_type <= PT_HIOS)) {
            return "OS-specific";
        } else if ((PT_LOPROC <= p_type) && (p_type <= PT_HIPROC)) {
            return "Processor-specific";
        } else {
            return "Unknown";
        }
    };

    SegmentInfosForReloc segment_reloc_info;
    SysmemState &sysmem = *kernel.obj_store.get<SysmemState>();
    const SceKernelModulePtr kernelModuleInfo = std::make_shared<KernelModule>();

    const auto free_all_segments = [&] {
        for (const MemBlockRef &block : kernelModuleInfo->segment_blocks) {
            if (block)
                free_block(mem, sysmem, block);
        }
    };

    for (Elf_Half seg_index = 0; seg_index < elf.e_phnum; ++seg_index) {
        const Elf32_Phdr &seg_header = segments[seg_index];
        // A SELF says where each segment is in the segment info, and the
        // program header's p_offset describes the ELF the SELF was made from
        // rather than the SELF itself. The two agree only when the whole ELF
        // was embedded at header_len, which is what fake SELFs used to do and
        // no real one does.
        const uint8_t *const seg_bytes = is_self
            ? (image_bytes + seg_infos[seg_index].offset)
            : (elf_bytes + seg_header.p_offset);

        const auto uncompress_segment = [&](void *dst) {
            unsigned long dest_bytes = seg_header.p_filesz;
            const uint8_t *const compressed_segment_bytes = image_bytes + seg_infos[seg_index].offset;
            int res = mz_uncompress(static_cast<unsigned char *>(dst), &dest_bytes, compressed_segment_bytes, static_cast<mz_ulong>(seg_infos[seg_index].length));
            assert(res == MZ_OK);
        };

        LOG_DEBUG_IF(LOG_MODULE_LOADING, "    [{}] (p_type: {}): p_offset: {}, p_vaddr: {}, p_paddr: {}, p_filesz: {}, p_memsz: {}, p_flags: {}, p_align: {}", get_seg_header_string(seg_header.p_type), log_hex(seg_header.p_type), log_hex(seg_header.p_offset), log_hex(seg_header.p_vaddr), log_hex(seg_header.p_paddr), log_hex(seg_header.p_filesz), log_hex(seg_header.p_memsz), log_hex(seg_header.p_flags), log_hex(seg_header.p_align));

        if (is_self && seg_infos[seg_index].encryption != 2) { // 0 should also be valid?
            LOG_ERROR("Cannot load ELF {}: invalid segment encryption status {}.", self_path, seg_infos[seg_index].encryption);
            free_all_segments();
            return -1;
        }

        if (seg_header.p_type == PT_NULL) {
            // Nothing to do.
        } else if (seg_header.p_type == PT_LOAD) {
            if (seg_header.p_memsz != 0) {
                if (seg_index >= MODULE_INFO_NUM_SEGMENTS) {
                    LOG_ERROR("Cannot load ELF {}: segment {} should not be loadable.", self_path, seg_index);
                    free_all_segments();
                    return -1;
                }

                // A segment is a memory block of its own that the app has no UID for, from the page of
                // its address to the end of the page of its last byte
                const bool is_text = (seg_header.p_flags & MODULE_SEGMENT_PERM_MASK) == MODULE_SEGMENT_PERM_TEXT;
                const MemBlockTypeInfo &info = *find_type_info(is_text ? SCE_KERNEL_MEMBLOCK_TYPE_USER_RX : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW);
                // A relocatable app's code block has a page with no memory below and above the code, and
                // goes anywhere
                const bool code_extras = is_text && (flags & SCE_KERNEL_MODULE_FLAG_MAIN) && isRelocatable && !(elf.e_flags & EF_SCE_NO_CODE_EXTRAS) && !kernel.no_code_extras;
                const SceSize extra_size = code_extras ? CODE_EXTRA_SIZE : 0;
                const Address page_offset = seg_header.p_vaddr % GUEST_PAGE_SIZE;
                const uint64_t block_end = align(static_cast<uint64_t>(seg_header.p_vaddr) + seg_header.p_memsz, GUEST_PAGE_SIZE);
                const Address block_base = seg_header.p_vaddr - page_offset;
                const uint64_t block_size_64 = block_end - block_base + 2 * extra_size;
                // A segment gets no block when it runs past the end of the address space, when its block is 4 GiB
                // or more, when it has more bytes in the file than in memory, or when a module with fixed addresses
                // asks for the first page
                const bool fits = block_end <= (UINT64_C(1) << 32) && block_size_64 < (UINT64_C(1) << 32) && seg_header.p_filesz <= seg_header.p_memsz && (block_base || isRelocatable);
                const SceSize block_size = fits ? static_cast<SceSize>(block_size_64) : 0;
                auto block = code_extras
                    ? alloc_block(mem, sysmem, SEGMENT_BLOCK_NAME, info, block_size, { .attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_LOW | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_EXTRA_HIGH, .extraLow = extra_size, .extraHigh = extra_size })
                    : alloc_block(mem, sysmem, SEGMENT_BLOCK_NAME, info, block_size, { .attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_VBASE, .vbase = Ptr<void>(block_base) });
                // A relocatable module goes anywhere when it can't have the address it asks for
                if (!block && isRelocatable && !code_extras)
                    block = alloc_block(mem, sysmem, SEGMENT_BLOCK_NAME, info, block_size, {});
                if (!block) {
                    LOG_CRITICAL("Loading {} ELF {} failed: Could not allocate {} bytes @ {} for segment {}.", (isRelocatable) ? "relocatable" : "fixed", self_path, log_hex(seg_header.p_memsz), log_hex(seg_header.p_vaddr), seg_index);
                    free_all_segments();
                    return SCE_KERNEL_ERROR_NO_MEMORY; // TODO is this correct?
                }
                const Address segment_address = (*block)->mapped_base() + page_offset;
                const SceSize mapped_size = (*block)->mapped_size();
                kernelModuleInfo->segment_blocks[seg_index] = std::move(*block);

                const Ptr<uint8_t> seg_ptr(segment_address);
                if (is_self && seg_infos[seg_index].compression == 2) {
                    uncompress_segment(seg_ptr.get(mem));
                } else {
                    memcpy(seg_ptr.get(mem), seg_bytes, seg_header.p_filesz);
                }
                // The bytes of a code segment's block before and after the segment's file bytes hold 0xB6
                if (is_text) {
                    std::fill_n(seg_ptr.get(mem) - page_offset, page_offset, uint8_t{ 0xB6 });
                    std::fill_n(seg_ptr.get(mem) + seg_header.p_filesz, mapped_size - page_offset - seg_header.p_filesz, uint8_t{ 0xB6 });
                }

                segment_reloc_info[seg_index] = { segment_address, seg_header.p_vaddr, seg_header.p_memsz };
            }
        } else if (seg_header.p_type == PT_SCE_RELA) {
            const void *reloc_data = seg_bytes;
            std::unique_ptr<uint8_t[]> uncompressed;

            if (is_self && seg_infos[seg_index].compression == 2) {
                uncompressed = std::make_unique<uint8_t[]>(seg_header.p_filesz);
                uncompress_segment(uncompressed.get());
                reloc_data = uncompressed.get();
            }

            if (!relocate(reloc_data, seg_header.p_filesz, segment_reloc_info, mem)) {
                free_all_segments();
                return -1;
            }
        } else if ((seg_header.p_type == PT_SCE_COMMENT) || (seg_header.p_type == PT_SCE_VERSION)
            || (seg_header.p_type == PT_ARM_EXIDX) /* TODO: this may be important and require being loaded */) {
            LOG_INFO("{}: Skipping special segment {}...", self_path, log_hex(seg_header.p_type));
        } else {
            LOG_CRITICAL("{}: Skipping segment with unknown p_type {}!", self_path, log_hex(seg_header.p_type));
        }
    }

    if (kernel.debugger.dump_elfs) {
        const uint8_t *dump_begin = is_self ? (image_bytes + self_header.header_len) : elf_bytes;
        const uint8_t *dump_end;

        if (is_self) {
            dump_end = image_bytes + self_header.self_filesize;
        } else {
            size_t elf_size = 0;
            auto dump_segments = reinterpret_cast<const Elf32_Phdr *>(elf_bytes + elf.e_phoff);
            for (const auto &[seg_index, segment] : segment_reloc_info) {
                uint8_t *seg_bytes = Ptr<uint8_t>(segment.addr).get(mem);
                elf_size = std::max(elf_size, static_cast<size_t>(dump_segments[seg_index].p_offset) + static_cast<size_t>(dump_segments[seg_index].p_filesz));
            }
            dump_end = elf_bytes + elf_size;
        }

        std::vector<uint8_t> dump_elf(dump_begin, dump_end);
        if (is_self) {
            dump_elf.resize(self_header.elf_filesize);
        }

        Elf32_Phdr *dump_segments = reinterpret_cast<Elf32_Phdr *>(dump_elf.data() + elf.e_phoff);
        uint16_t last_index = 0;
        for (const auto &[seg_index, segment] : segment_reloc_info) {
            uint8_t *seg_bytes = Ptr<uint8_t>(segment.addr).get(mem);
            memcpy(dump_elf.data() + dump_segments[seg_index].p_offset, seg_bytes, dump_segments[seg_index].p_filesz);
            dump_segments[seg_index].p_vaddr = segment.addr;
            last_index = std::max(seg_index, last_index);
        }
        fs::create_directories(dump_path);
        const auto start = dump_segments[0].p_vaddr;
        const auto end = dump_segments[last_index].p_vaddr + dump_segments[last_index].p_filesz;
        const auto elf_name = fs::path(self_path).filename().stem().string();
        const auto filename = dump_path / fmt::format("{}-{}_{}.elf", log_hex_full(start), log_hex_full(end), elf_name);
        fs_utils::dump_data(filename, dump_elf.data(), dump_elf.size());
    }

    const unsigned int module_info_segment_index = elf.e_entry >> 30;
    const Ptr<const uint8_t> module_info_segment_address = Ptr<const uint8_t>(segment_reloc_info[module_info_segment_index].addr);
    const uint8_t *const module_info_segment_bytes = module_info_segment_address.get(mem);
    const sce_module_info_raw *const module_info = reinterpret_cast<const sce_module_info_raw *>(module_info_segment_bytes + module_info_offset);

    for (const auto &[seg, infos] : segment_reloc_info) {
        LOG_INFO("Loaded module segment {} @ [0x{:08X} - 0x{:08X} / 0x{:08X}] (size: 0x{:08X}) of module {}", seg, infos.addr, infos.addr + infos.size, infos.p_vaddr, infos.size, self_path);
    }

    kernelModuleInfo->info_segment_address = module_info_segment_address;
    kernelModuleInfo->info_offset = module_info_offset;
    kernelModuleInfo->flags = flags;
    kernelModuleInfo->set_state(ModuleState::loaded);
    // The app info starts with the program authority ID
    if (is_self)
        memcpy(&kernelModuleInfo->auth_id, image_bytes + self_header.appinfo_offset, sizeof(kernelModuleInfo->auth_id));

    auto *sceKernelModuleInfo = &kernelModuleInfo->info;
    sceKernelModuleInfo->size = sizeof(*sceKernelModuleInfo);
    strncpy(sceKernelModuleInfo->module_name, module_info->name, 28);
    // unk28
    if (module_info->module_start != 0xffffffff && module_info->module_start != 0)
        sceKernelModuleInfo->start_entry = module_info_segment_address + module_info->module_start;
    // unk30
    if (module_info->module_stop != 0xffffffff && module_info->module_stop != 0)
        sceKernelModuleInfo->stop_entry = module_info_segment_address + module_info->module_stop;

    // Unwind bounds are segment-relative; absent tables must remain null.
    const auto relocate_offset = [&](uint32_t offset) {
        return Ptr<const void>((offset == 0 || offset == 0xFFFFFFFF) ? 0 : (module_info_segment_address.address() + offset));
    };
    sceKernelModuleInfo->exidx_top = relocate_offset(module_info->exidx_top);
    sceKernelModuleInfo->exidx_btm = relocate_offset(module_info->exidx_end);
    sceKernelModuleInfo->extab_top = relocate_offset(module_info->extab_top);
    sceKernelModuleInfo->extab_btm = relocate_offset(module_info->extab_end);

    sceKernelModuleInfo->tlsInit = Ptr<const void>(!module_info->tls_start ? 0 : (module_info_segment_address.address() + module_info->tls_start));
    sceKernelModuleInfo->tlsInitSize = module_info->tls_filesz;
    sceKernelModuleInfo->tlsAreaSize = module_info->tls_memsz;

    if (sceKernelModuleInfo->tlsInit) {
        kernel.tls_address = sceKernelModuleInfo->tlsInit;
        kernel.tls_psize = sceKernelModuleInfo->tlsInitSize;
        kernel.tls_msize = sceKernelModuleInfo->tlsAreaSize;
    }

    strncpy(sceKernelModuleInfo->path, self_path.c_str(), 255);

    for (Elf_Half segment_index = 0; segment_index < elf.e_phnum; ++segment_index) {
        // Skip non-loadable segments
        auto it = segment_reloc_info.find(segment_index);
        if (it == segment_reloc_info.end())
            continue;

        SceKernelSegmentInfo &segment = sceKernelModuleInfo->segments[segment_index];
        segment.size = sizeof(segment);
        segment.perms = segments[segment_index].p_flags & MODULE_SEGMENT_PERM_MASK;
        segment.vaddr = it->second.addr;
        segment.memsz = segments[segment_index].p_memsz;
        segment.filesz = segments[segment_index].p_filesz;
    }

    LOG_INFO("Linking {} {}...", is_self ? "SELF" : "ELF", self_path);
    if (self_path.contains("eboot.bin"))
        LOG_INFO("eboot.bin module NID: {}", log_hex(module_info->module_nid));

    load_exports(*kernelModuleInfo, *module_info, module_info_segment_address, kernel, mem);

    if (!load_imports(*kernelModuleInfo, *module_info, module_info_segment_address, segment_reloc_info, kernel, mem)) {
        load_imports(*kernelModuleInfo, *module_info, module_info_segment_address, segment_reloc_info, kernel, mem, true);
        return -1;
    }

    // From the import table, since the stubs get their binding infos only when the module starts
    const std::vector<Address> signal_imports = func_import_stubs(mem, *module_info, module_info_segment_address, 0xE6B761D1); // sceKernelSignalSema
    constexpr uint32_t ELF_PF_X = 1;
    for (const auto &[index, segment] : segment_reloc_info) {
        if ((segments[index].p_flags & ELF_PF_X) && segments[index].p_filesz <= segment.size) {
#ifdef __SWITCH__
            if (index == 0 && strncmp(module_info->name, "Jak2_retail_psp2", sizeof(module_info->name)) == 0)
                fix_jak2_gui_lookup(kernel, mem, segment.addr, segments[index].p_filesz);
            if (index == 0 && strncmp(module_info->name, "WILLOWGAME_NGP_SHIPPING", sizeof(module_info->name)) == 0)
                fix_borderlands2_callback_publish(kernel, mem, segment.addr, segments[index].p_filesz);
            if (self_path == "app0:uncharted.self" && index == 0)
                fix_uncharted_job_drain(kernel, mem, segment.addr, segments[index].p_filesz, kernelModuleInfo->job_drain_code);
#endif
            const auto fixed = fix_pthread_semaphore_post({ Ptr<uint8_t>(segment.addr).get(mem), segments[index].p_filesz }, segment.addr, signal_imports);
            if (fixed) {
                kernel.invalidate_jit_cache(segment.addr, segments[index].p_filesz);
            }
        }
    }

#ifdef VITA3K_NATIVE_CPU
    // Loaded, relocated, linked and patched: the code runs where it is from here on.
    for (const auto &[index, segment] : segment_reloc_info) {
        if (!(segments[index].p_flags & ELF_PF_X))
            continue;
        if (segments[index].p_flags & 2 /* PF_W */)
            LOG_WARN("{}: segment {} is writable and executable; only executable here", self_path, index);
        const size_t code_bytes = std::min<size_t>(segments[index].p_filesz, segment.size);
        const size_t tls_reads = native_patch_tls_reads(Ptr<uint8_t>(segment.addr).get(mem), code_bytes);
        const size_t exclusives = native_patch_exclusives(Ptr<uint8_t>(segment.addr).get(mem), code_bytes);
        if (!set_guest_code_executable(mem, segment.addr, segment.size)) {
            LOG_CRITICAL("{}: could not make segment {} executable", self_path, index);
            return -1;
        }
        LOG_INFO("{}: segment {} executable at {} (+{}), {} TLS register reads redirected, {} exclusive pairs ordered", self_path, index,
            log_hex(segment.addr), log_hex(segment.size), tls_reads, exclusives);
    }
#endif

    const SceUID uid = kernel.get_next_uid();
    sceKernelModuleInfo->modid = uid;
    {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        kernel.loaded_modules[uid] = kernelModuleInfo;
    }
    {
        const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
        kernel.module_uid_by_nid[module_info->module_nid] = uid;
    }

    return uid;
}

int unload_self(KernelState &kernel, MemState &mem, KernelModule &module) {
    LOG_INFO("Unlinking self...");
    const sce_module_info_raw *const module_info = reinterpret_cast<const sce_module_info_raw *>(module.info_segment_address.get(mem) + module.info_offset);
    // A start or stop that failed in the middle of the libraries leaves the module partly linked,
    // which goes with it so that nothing points into freed memory
    {
        const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
        link_imports(kernel, mem, module, false);
        for (ExportLibrary &library : module.libraries) {
            if (library.registered)
                unregister_library(kernel, mem, library, true);
        }
    }

    SegmentInfosForReloc segment_reloc_info;
    for (int i = 0; i < MODULE_INFO_NUM_SEGMENTS; i++) {
        const auto &segment = module.info.segments[i];
        if (segment.size == 0)
            continue;

        segment_reloc_info[i] = { segment.vaddr.address(), 0, segment.memsz }; // p_vaddr is not used in variable relocations
    }

    if (!load_imports(module, *module_info, module.info_segment_address, segment_reloc_info, kernel, mem, true)) {
        return -1;
    }

    SceUID mod_nid = module_info->module_nid;

#ifdef __SWITCH__
    if (module.job_drain_code) {
        kernel.invalidate_jit_cache(module.job_drain_code, UNCHARTED_JOB_DRAIN_CODE_SIZE);
        deallocate(mem, std::exchange(module.job_drain_code, 0));
    }
#endif

    // last step: free the memory
    SysmemState &sysmem = *kernel.obj_store.get<SysmemState>();
    for (int i = 0; i < MODULE_INFO_NUM_SEGMENTS; i++) {
        const auto &segment = module.info.segments[i];
        if (segment.size == 0)
            continue;

        kernel.invalidate_jit_cache(segment.vaddr.address(), segment.memsz);
        free_block(mem, sysmem, std::exchange(module.segment_blocks[i], nullptr));
    }

    {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        kernel.loaded_modules.erase(module.info.modid);
    }
    {
        const std::lock_guard<std::mutex> guard(kernel.export_nids_mutex);
        // Another copy of the file may have the NID now
        if (const auto it = kernel.module_uid_by_nid.find(mod_nid); it != kernel.module_uid_by_nid.end() && it->second == static_cast<uint32_t>(module.info.modid))
            kernel.module_uid_by_nid.erase(it);
    }

    return 0;
}
