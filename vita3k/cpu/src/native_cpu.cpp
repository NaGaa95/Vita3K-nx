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

#include <cpu/impl/native_cpu.h>
#include <cpu/native.h>
#include <cpu/state.h>
#include <mem/functions.h>
#include <util/log.h>

#include <switch.h>

#include <algorithm>
#include <cstring>
#include <mutex>

enum : uint32_t {
    NATIVE_EXIT_IMPORT = 1,
    NATIVE_EXIT_HALT = 2,
    NATIVE_EXIT_FAULT = 3,
};

extern "C" {
uint32_t native_cpu_enter(NativeContext *ctx);
void native_import_entry();
void native_halt_entry();
void native_fault_entry();

// Offset of this program's libnx TLS slot within a thread's TLS block: the
// exit entries find the running thread's NativeContext there.
__attribute__((used)) uint32_t native_cpu_tls_offset = 0;
}

static s32 g_tls_slot = -1;

static const char *fault_name(uint32_t type);

static void init_tls_slot() {
    static std::once_flag once;
    std::call_once(once, [] {
        g_tls_slot = threadTlsAlloc(nullptr);
        if (g_tls_slot < 0) {
            LOG_CRITICAL("Native CPU: no free libnx TLS slot");
            return;
        }
        // threadTlsSet's slots sit at a fixed place in the TLS block; find it
        // rather than relying on libnx's internal layout.
        static int marker;
        threadTlsSet(g_tls_slot, &marker);
        const uint8_t *const tls = static_cast<const uint8_t *>(armGetTls());
        for (uint32_t off = 0; off < 0x200; off += sizeof(void *)) {
            if (*reinterpret_cast<void *const *>(tls + off) == &marker) {
                native_cpu_tls_offset = off;
                break;
            }
        }
        threadTlsSet(g_tls_slot, nullptr);
        LOG_INFO("Native CPU: context slot {} at TLS + {}", g_tls_slot, log_hex(native_cpu_tls_offset));
    });
}

NativeCPU::NativeCPU(MemState &mem, SceUID thread_id, std::size_t processor_id)
    : CPUState(mem, thread_id, processor_id) {
    init_tls_slot();
}

// How many imports run() may handle itself before it returns to the thread's
// run loop anyway (which yields the guest scheduler's token when due).
static constexpr uint32_t FAST_IMPORT_BUDGET = 128;

GuestExit NativeCPU::run(RunMode) {
    // There is no single-stepping on the CPU itself: a step runs to the next exit.
    if (stop_requested.exchange(false))
        return { GuestExit::Kind::stopped };
    uint32_t reason;
    for (uint32_t budget = FAST_IMPORT_BUDGET;;) {
        // Set each time: an import that runs a guest callback goes through a
        // nested run(), which clears it.
        threadTlsSet(g_tls_slot, &ctx);
        reason = native_cpu_enter(&ctx);
        if (reason != NATIVE_EXIT_IMPORT || !fast_import || budget-- == 0)
            break;
        // Short imports that never block or end the thread (fast_import's list)
        // run here and the guest resumes at once, without the run loop's locking
        // and scheduling around every call. The NID follows the veneer's return.
        const uint32_t nid = *reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ctx.r[15] + 4));
        if (!fast_import(fast_import_thread, nid))
            break;
        if ((stop_requested.load(std::memory_order_relaxed) && stop_requested.exchange(false)) || abort_pending.load(std::memory_order_relaxed)) {
            threadTlsSet(g_tls_slot, nullptr);
            return { GuestExit::Kind::stopped };
        }
    }
    threadTlsSet(g_tls_slot, nullptr);
    switch (reason) {
    case NATIVE_EXIT_IMPORT:
        // The NID follows the veneer's return, as it follows Vita3K's svc stubs.
        return { GuestExit::Kind::import, *reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(ctx.r[15] + 4)) };
    case NATIVE_EXIT_HALT:
        return { GuestExit::Kind::returned, ctx.r[0] };
    case NATIVE_EXIT_FAULT:
        LOG_ERROR("Guest fault: {} at {} ({}, instruction {}), address {}, ESR {} (class {})", fault_name(ctx.fault_type),
            log_hex(ctx.fault_pc & ~1u), (ctx.fault_pc & 1) ? "Thumb" : "ARM", log_hex(ctx.fault_instruction),
            log_hex(ctx.fault_address), log_hex(ctx.fault_esr), log_hex(ctx.fault_esr >> 26));
        LOG_ERROR("  r0 {} r1 {} r2 {} r3 {} r4 {} r5 {} r6 {} r7 {}", log_hex(ctx.r[0]), log_hex(ctx.r[1]),
            log_hex(ctx.r[2]), log_hex(ctx.r[3]), log_hex(ctx.r[4]), log_hex(ctx.r[5]), log_hex(ctx.r[6]), log_hex(ctx.r[7]));
        LOG_ERROR("  r8 {} r9 {} r10 {} r11 {} r12 {} sp {} lr {}", log_hex(ctx.r[8]), log_hex(ctx.r[9]),
            log_hex(ctx.r[10]), log_hex(ctx.r[11]), log_hex(ctx.r[12]), log_hex(ctx.r[13]), log_hex(ctx.r[14]));
        set_pc(ctx.fault_pc);
        return { GuestExit::Kind::fault };
    default:
        LOG_CRITICAL("Native CPU: unknown exit {}", reason);
        return { GuestExit::Kind::fault };
    }
}

// ---------------------------------------------------------------------------
// Traps in guest code (libnx32's AArch32 user exception handler).
//
// It runs on the faulting thread, on libnx's exception stack, so it can find
// the thread's NativeContext but must not take locks (no logging, no malloc).
// Return 0 resumes the thread with the changed registers; anything else lets
// the kernel end the process, as for faults in Vita3K's own code.

static constexpr uint64_t GUEST_WINDOW_START = 0x80000000;
static constexpr uint64_t GUEST_WINDOW_END = 0xC0000000;

static const char *fault_name(uint32_t type) {
    switch (type) {
    case ThreadExceptionType32_InstructionAbort: return "instruction abort";
    case ThreadExceptionType32_DataAbort: return "data abort";
    case ThreadExceptionType32_UnalignedInstruction: return "unaligned instruction";
    case ThreadExceptionType32_UnalignedData: return "unaligned data access";
    case ThreadExceptionType32_UndefinedInstruction: return "undefined instruction";
    case ThreadExceptionType32_ExceptionInstruction: return "exception instruction";
    case ThreadExceptionType32_MemorySystemError: return "memory system error";
    case ThreadExceptionType32_FpuException: return "FPU exception";
    default: return "fault";
    }
}

static uint32_t *trap_register(ThreadExceptionInfo32 *info, ThreadExceptionFrame32 *frame, unsigned reg) {
    if (reg < 8)
        return &info->r[reg];
    if (reg < 13)
        return &frame->r8_12[reg - 8];
    if (reg == 13)
        return &info->sp;
    if (reg == 14)
        return &info->lr;
    return nullptr; // pc
}

// A coprocessor 15 register access (MRC/MCR), as the recompiler's CP15
// handled it: the TLS register and SCTLR/DACR keep values, everything else
// reads 0 and ignores writes.
static void emulate_cp15(NativeContext *ctx, ThreadExceptionInfo32 *info, ThreadExceptionFrame32 *frame,
    bool read, unsigned opc1, unsigned crn, unsigned crm, unsigned opc2, unsigned rt) {
    uint32_t *slot = nullptr;
    if (opc1 == 0 && crn == 13 && crm == 0 && opc2 == 3) {
        // TPIDRURO: the guest's TLS register lives in TPIDRURW (see the header).
        if (!read) {
            if (uint32_t *reg = trap_register(info, frame, rt)) {
                ctx->tpidrurw = *reg;
                __asm__ volatile("mcr p15, 0, %0, c13, c0, 2" ::"r"(*reg));
            }
            return;
        }
        __asm__ volatile("mrc p15, 0, %0, c13, c0, 2" : "=r"(ctx->tpidrurw));
        slot = &ctx->tpidrurw;
    } else if (opc1 == 0 && crn == 1 && crm == 0 && opc2 == 0) {
        slot = &ctx->sctlr;
    } else if (opc1 == 0 && crn == 3 && crm == 0 && opc2 == 0) {
        slot = &ctx->dacr;
    }
    if (read) {
        const uint32_t value = slot ? *slot : 0;
        if (uint32_t *reg = trap_register(info, frame, rt))
            *reg = value;
        else // Rt == pc: the flags take bits 31-28
            info->pstate = (info->pstate & 0x0FFFFFFFu) | (value & 0xF0000000u);
    } else if (slot) {
        if (const uint32_t *reg = trap_register(info, frame, rt))
            *slot = *reg;
    }
}

// Privileged instructions the recompiler let through. Returns the size of the
// emulated instruction (the pc advances past it), or 0 to treat it as a fault.
static uint32_t emulate_privileged(NativeContext *ctx, ThreadExceptionInfo32 *info, ThreadExceptionFrame32 *frame,
    bool thumb, uint32_t &instruction) {
    if (thumb) {
        const uint16_t hw1 = *reinterpret_cast<const uint16_t *>(static_cast<uintptr_t>(info->pc));
        instruction = hw1;
        if ((hw1 & 0xFFE8) == 0xB660) // CPS (16-bit): interrupts, nothing to do
            return 2;
        const bool wide = (hw1 & 0xE000) == 0xE000 && (hw1 & 0x1800) != 0;
        if (!wide)
            return 0;
        const uint16_t hw2 = *reinterpret_cast<const uint16_t *>(static_cast<uintptr_t>(info->pc + 2));
        instruction = (static_cast<uint32_t>(hw1) << 16) | hw2;
        if ((hw1 & 0xFF00) == 0xEE00 && (hw2 & 0x0F10) == 0x0F10) { // MRC/MCR p15
            emulate_cp15(ctx, info, frame, (hw1 & 0x0010) != 0, (hw1 >> 5) & 7, hw1 & 0xF, hw2 & 0xF, (hw2 >> 5) & 7, hw2 >> 12);
            return 4;
        }
        if (hw1 == 0xEEF8 && (hw2 & 0x0FFF) == 0x0A10) { // VMRS Rt, FPEXC: enabled
            if (uint32_t *reg = trap_register(info, frame, hw2 >> 12))
                *reg = 0x40000000;
            return 4;
        }
        if (hw1 == 0xEEE8 && (hw2 & 0x0FFF) == 0x0A10) // VMSR FPEXC, Rt
            return 4;
        if (hw1 == 0xF3AF && (hw2 & 0xFF00) == 0x8000) // CPS (32-bit)
            return 4;
        return 0;
    }
    const uint32_t insn = *reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(info->pc));
    instruction = insn;
    if ((insn & 0x0F000F10) == 0x0E000F10) { // MRC/MCR p15
        emulate_cp15(ctx, info, frame, (insn & 0x00100000) != 0, (insn >> 21) & 7, (insn >> 16) & 0xF, insn & 0xF,
            (insn >> 5) & 7, (insn >> 12) & 0xF);
        return 4;
    }
    if ((insn & 0x0FFF0FFF) == 0x0EF80A10) { // VMRS Rt, FPEXC
        if (uint32_t *reg = trap_register(info, frame, (insn >> 12) & 0xF))
            *reg = 0x40000000;
        return 4;
    }
    if ((insn & 0x0FFF0FFF) == 0x0EE80A10) // VMSR FPEXC, Rt
        return 4;
    if ((insn & 0xFFF1FE20) == 0xF1000000) // CPS
        return 4;
    return 0;
}

// Reads the guest instruction at pc (which the CPU just fetched, so its page is
// readable). Returns 0 if outside the guest window.
static uint32_t read_guest_instruction(uint32_t pc, bool thumb) {
    if (pc < GUEST_WINDOW_START || pc > GUEST_WINDOW_END - 2)
        return 0;
    if (thumb) {
        const uint16_t hw1 = *reinterpret_cast<const uint16_t *>(static_cast<uintptr_t>(pc));
        const bool wide = (hw1 & 0xE000u) == 0xE000u && (hw1 & 0x1800u) != 0;
        if (!wide || pc > GUEST_WINDOW_END - 4)
            return hw1;
        const uint16_t hw2 = *reinterpret_cast<const uint16_t *>(static_cast<uintptr_t>(pc + 2));
        return (static_cast<uint32_t>(hw1) << 16) | hw2;
    }
    if (pc > GUEST_WINDOW_END - 4)
        return 0;
    return *reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(pc));
}

// Emulates an unaligned LDR PC (Thumb-2 or ARM) that ARMv7 Cortex-A9 tolerated
// (e.g. a 2-byte-aligned jump table) but ARMv8 AArch32 traps with DFSC 0x21.
static bool emulate_unaligned_ldr_pc(ThreadExceptionInfo32 *info, ThreadExceptionFrame32 *frame,
    bool thumb, uint32_t &instruction) {
    const uint32_t far = info->far;
    if (far < GUEST_WINDOW_START || far > GUEST_WINDOW_END - 4)
        return false;
    instruction = read_guest_instruction(info->pc, thumb);

    bool matched = false;
    uint32_t *wb_reg = nullptr;
    uint32_t wb_val = 0;

    if (thumb) {
        const uint16_t hw1 = static_cast<uint16_t>(instruction >> 16);
        const uint16_t hw2 = static_cast<uint16_t>(instruction & 0xFFFFu);
        const unsigned rn = hw1 & 0xFu;
        if (rn != 15) {
            if ((hw1 & 0xFFF0u) == 0xF850u && (hw2 & 0xFFC0u) == 0xF000u) {
                // T2: LDR.W PC, [Rn, Rm, LSL #imm2]
                matched = true;
            } else if ((hw1 & 0xFFF0u) == 0xF8D0u && (hw2 & 0xF000u) == 0xF000u) {
                // T3: LDR.W PC, [Rn, #imm12]
                matched = true;
            } else if ((hw1 & 0xFFF0u) == 0xF850u && (hw2 & 0xF800u) == 0xF800u) {
                // T4: LDR.W PC, [Rn, #+/-imm8] (including pre/post-indexed writeback)
                const bool p = (hw2 & 0x0400u) != 0;
                const bool u = (hw2 & 0x0200u) != 0;
                const bool w = (hw2 & 0x0100u) != 0;
                if (w || (p && !u)) {
                    matched = true;
                    if (w) {
                        wb_reg = trap_register(info, frame, rn);
                        if (!wb_reg)
                            return false;
                        const uint32_t imm8 = hw2 & 0xFFu;
                        wb_val = u ? (*wb_reg + imm8) : (*wb_reg - imm8);
                    }
                }
            }
        }
    } else if ((instruction >> 28) != 0xFu) {
        // A1/A2: LDR PC, [Rn, #+/-imm12] or [Rn, +/-Rm, shift] (non-writeback, P=1, W=0)
        if ((instruction & 0x0D70F000u) == 0x0510F000u
            && (((instruction & 0x02000000u) == 0) || ((instruction & 0x00000010u) == 0))) {
            matched = true;
        }
    }

    if (!matched)
        return false;

    // Alignment fault has higher priority than translation fault on ARMv8, so verify
    // the guest address (and the next page if crossing a mapping boundary) is readable.
    MemoryInfo mem_info = {};
    u32 page_info = 0;
    if (R_FAILED(svcQueryMemory(&mem_info, &page_info, far)) || !(mem_info.perm & Perm_R))
        return false;
    if (static_cast<uint64_t>(far) + 4 > mem_info.addr + mem_info.size) {
        const uint64_t next_page = (static_cast<uint64_t>(far) + 4) & ~0xFFFull;
        if (R_FAILED(svcQueryMemory(&mem_info, &page_info, next_page)) || !(mem_info.perm & Perm_R))
            return false;
    }

    uint32_t target = 0;
    std::memcpy(&target, reinterpret_cast<const void *>(static_cast<uintptr_t>(far)), sizeof(target));
    if (wb_reg)
        *wb_reg = wb_val;
    info->pc = target & ~1u;
    info->pstate = (info->pstate & ~(0x20u | 0x0600FC00u)) | ((target & 1u) ? 0x20u : 0u);
    return true;
}

extern "C" Result __libnx_exception_handler32(u32 type, ThreadExceptionInfo32 *info, ThreadExceptionFrame32 *frame) {
    // Mesosphère reports an undefined instruction and a trapped coprocessor
    // access from AArch32 as an "instruction abort" too: the syndrome's
    // exception class tells them apart.
    const uint32_t exception_class = info->esr >> 26;

    // A write to guest memory the texture cache write-protected, from guest
    // code or from Vita3K's own (a data abort from EL0, a write, a permission
    // fault): mem.cpp notes it and makes the page writable, and the write is
    // retried.
    // A write to guest code (code written while the program runs: a hook, a
    // loader's patch) makes its page writable; running code from a page that
    // is not code makes it code; and a page caught while being remapped is
    // waited for. In each case the access is retried.
    const uint32_t fault_status = info->esr & 0x3Cu; // translation 0x04, permission 0x0C (any level)
    if (exception_class == 0x24 && (info->esr & (1u << 6)) != 0 && fault_status == 0x0Cu
        && identity_handle_write_fault(info->far))
        return 0;
    if (exception_class == 0x20 && fault_status == 0x0Cu
        && (identity_handle_exec_fault(info->far) || identity_handle_exec_fault(info->pc)))
        return 0;
    if ((exception_class == 0x24 || exception_class == 0x20) && fault_status == 0x04u
        && (identity_handle_unmapped_fault(info->far) || (exception_class == 0x20 && identity_handle_unmapped_fault(info->pc))))
        return 0;

    if (g_tls_slot < 0 || info->pc < GUEST_WINDOW_START || info->pc >= GUEST_WINDOW_END)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput); // Vita3K's own code: end the process
    NativeContext *const ctx = static_cast<NativeContext *>(threadTlsGet(g_tls_slot));
    if (!ctx)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    const bool thumb = (info->pstate & 0x20) != 0;
    uint32_t instruction = 0;
    // Unknown (0x00), CP15 MCR/MRC (0x03), CP15 MCRR/MRRC (0x04) and
    // floating-point access (0x07) leave the pc fetchable, so its instruction
    // can be read and maybe emulated.
    if (exception_class == 0x00 || exception_class == 0x03 || exception_class == 0x04 || exception_class == 0x07) {
        if (const uint32_t size = emulate_privileged(ctx, info, frame, thumb, instruction)) {
            info->pc += size;
            return 0;
        }
    } else if (exception_class == 0x24) {
        if ((info->esr & (1u << 6)) == 0 && (info->esr & 0x3Fu) == 0x21u
            && emulate_unaligned_ldr_pc(info, frame, thumb, instruction)) {
            return 0;
        }
        if (instruction == 0)
            instruction = read_guest_instruction(info->pc, thumb);
    }

    // A guest fault: end this run of guest code (native_fault_entry saves the
    // registers as they are now and returns from native_cpu_enter).
    ctx->fault_type = type;
    ctx->fault_esr = info->esr;
    ctx->fault_pc = info->pc | (thumb ? 1 : 0);
    ctx->fault_address = info->far;
    ctx->fault_instruction = instruction;
    info->pc = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&native_fault_entry));
    info->pstate &= ~(0x20u | 0x0600FC00u); // ARM state, no IT block
    return 0;
}

void NativeCPU::request_stop() {
    // A thread running guest code cannot be interrupted; it sees the request
    // (exit or delete) the next time it returns to Vita3K. This only keeps a
    // thread that is not running from entering the guest again.
    stop_requested = true;
}

void NativeCPU::set_reg(uint8_t idx, uint32_t val) {
    // The pc is kept without the Thumb bit (CPUState::set_pc moves it to the cpsr first).
    ctx.r[idx] = idx == 15 ? (val & ~1u) : val;
}

float NativeCPU::get_float_reg(uint8_t idx) {
    float value;
    std::memcpy(&value, reinterpret_cast<const uint8_t *>(ctx.d) + idx * sizeof(float), sizeof(value));
    return value;
}

void NativeCPU::set_float_reg(uint8_t idx, float val) {
    std::memcpy(reinterpret_cast<uint8_t *>(ctx.d) + idx * sizeof(float), &val, sizeof(val));
}

CPUContext NativeCPU::get_context() {
    CPUContext out;
    static_assert(sizeof(out.cpu_registers) == sizeof(ctx.r));
    static_assert(sizeof(out.fpu_registers) == sizeof(ctx.d));
    std::memcpy(out.cpu_registers.data(), ctx.r, sizeof(ctx.r));
    std::memcpy(out.fpu_registers.data(), ctx.d, sizeof(ctx.d));
    out.cpsr = ctx.cpsr;
    out.fpscr = ctx.fpscr;
    out.tpidrurw = guest_tpidrurw;
    return out;
}

void NativeCPU::set_context(const CPUContext &new_ctx) {
    std::memcpy(ctx.r, new_ctx.cpu_registers.data(), sizeof(ctx.r));
    std::memcpy(ctx.d, new_ctx.fpu_registers.data(), sizeof(ctx.d));
    ctx.cpsr = new_ctx.cpsr;
    ctx.fpscr = new_ctx.fpscr;
    guest_tpidrurw = new_ctx.tpidrurw;
}

void NativeCPU::clear_exclusive() {
    __asm__ volatile("clrex" ::: "memory");
}

#ifdef __SWITCH__
// No code-memory pool to hand back: nothing is translated.
SwitchJitPoolShutdownResult switch_shutdown_jit_code_pool() {
    return {};
}
#endif

// ---------------------------------------------------------------------------
// Code the loader and the kernel place in guest memory (ARM state).

void native_make_import_veneer(uint32_t *veneer, uint32_t nid) {
    veneer[0] = 0xE1A0C00F; // mov r12, pc      r12 = veneer + 8
    veneer[1] = 0xE59FF004; // ldr pc, [pc, #4] native_import_entry
    veneer[2] = 0xE1A0F00E; // mov pc, lr       where the call resumes
    veneer[3] = nid; // read at pc + 4, as with Vita3K's svc stubs
    veneer[4] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&native_import_entry));
}

#define NATIVE_IMPORTS(code)                                              \
    code(0xF65D4917, sceGxmTextureGetType)                                \
    code(0x5341BD46, sceGxmTextureGetData)                                \
    code(0x855814C4, sceGxmTextureSetData)                                \
    code(0xE868D2B3, sceGxmTextureGetFormat)                              \
    code(0xFC943596, sceGxmTextureSetFormat)                              \
    code(0xF23FCE81, sceGxmTextureGetGammaMode)                           \
    code(0xA6D9F4DA, sceGxmTextureSetGammaMode)                           \
    code(0x126A3EB3, sceGxmTextureGetWidth)                               \
    code(0x5420A086, sceGxmTextureGetHeight)                              \
    code(0x2EA178BE, sceGxmTextureSetWidth)                               \
    code(0x5A690B60, sceGxmTextureSetWidth)                               \
    code(0xAEE7FDD1, sceGxmTextureSetHeight)                              \
    code(0x1B20D5DF, sceGxmTextureSetHeight)                              \
    code(0x2DE55DA5, sceGxmTextureGetLodBias)                             \
    code(0xBE524A2C, sceGxmTextureGetLodMin)                              \
    code(0xAE7FBB51, sceGxmTextureGetMagFilter)                           \
    code(0x920666C6, sceGxmTextureGetMinFilter)                           \
    code(0xCE94CA15, sceGxmTextureGetMipFilter)                           \
    code(0xF7B7B1E4, sceGxmTextureGetMipmapCount)                         \
    code(0x4CC42929, sceGxmTextureGetMipmapCountUnsafe)                   \
    code(0xD2DC4643, sceGxmTextureSetMipmapCount)                         \
    code(0x512BB86C, sceGxmTextureGetNormalizeMode)                       \
    code(0xDD6AABFA, sceGxmTextureSetPalette)                             \
    code(0xB0BD52F3, sceGxmTextureGetStride)                              \
    code(0x58D0EB0A, sceGxmTextureSetStride)                              \
    code(0x2AE22788, sceGxmTextureGetUAddrMode)                           \
    code(0xC037DA83, sceGxmTextureGetUAddrModeSafe)                       \
    code(0x46136CA9, sceGxmTextureGetVAddrMode)                           \
    code(0xD2F0D9C1, sceGxmTextureGetVAddrModeSafe)                       \
    code(0x416764E3, sceGxmTextureSetMinFilter)                           \
    code(0xFA695FD7, sceGxmTextureSetMagFilter)                           \
    code(0x1CA9FE0B, sceGxmTextureSetMipFilter)                           \
    code(0xB79E43DD, sceGxmTextureSetLodMin)                              \
    code(0xB65EE6F7, sceGxmTextureSetLodBias)                             \
    code(0x4281763E, sceGxmTextureSetUAddrMode)                           \
    code(0x126CDAA3, sceGxmTextureSetVAddrMode)                           \
    code(0xDBA8D061, sceGxmProgramParameterGetArraySize)                  \
    code(0x1997DC17, sceGxmProgramParameterGetCategory)                   \
    code(0x7B9023C3, sceGxmProgramParameterGetType)                       \
    code(0xBD2998D1, sceGxmProgramParameterGetComponentCount)             \
    code(0xBB58267D, sceGxmProgramParameterGetContainerIndex)             \
    code(0x5C79D59A, sceGxmProgramParameterGetResourceIndex)              \
    code(0x65DD0C84, sceGxmSetUniformDataF)                               \
    code(0xB7626A93, sceGxmSetPrecomputedVertexState)                     \
    code(0xF8952750, sceGxmSetPrecomputedFragmentState)                   \
    code(0xBE5A68EF, sceGxmPrecomputedVertexStateGetDefaultUniformBuffer) \
    code(0xDBF97ED6, sceGxmPrecomputedStateSetUniformBuffer)              \
    code(0xB452F1FB, sceGxmPrecomputedStateSetUniformBuffer)              \
    code(0xE1CA72AE, sceGxmSetCullMode)                                   \
    code(0x0DE9AEB7, sceGxmSetTwoSidedEnable)                             \
    code(0x14BD831F, sceGxmSetFrontDepthFunc)                             \
    code(0xB042A4D2, sceGxmSetBackDepthFunc)                              \
    code(0xF32CBF34, sceGxmSetFrontDepthWriteEnable)                      \
    code(0xC18B706B, sceGxmSetBackDepthWriteEnable)                       \
    code(0xFD93209D, sceGxmSetFrontPolygonMode)                           \
    code(0xF66EC6FE, sceGxmSetBackPolygonMode)                            \
    code(0xAAA97F81, sceGxmSetFrontDepthBias)                             \
    code(0x17B3BF86, sceGxmSetBackDepthBias)                              \
    code(0x8FA6FE44, sceGxmSetFrontStencilRef)                            \
    code(0x866A0517, sceGxmSetBackStencilRef)                             \
    code(0xB8645A9A, sceGxmSetFrontStencilFunc)                           \
    code(0x1A68C8D2, sceGxmSetBackStencilFunc)                            \
    code(0x895DF2E9, sceGxmSetVertexStream)                               \
    code(0x29C34DF5, sceGxmSetFragmentTexture)                            \
    code(0x9EB4380F, sceGxmSetVertexTexture)                              \
    code(0xEA0FC310, sceGxmSetFragmentUniformBuffer)                      \
    code(0xC68015E4, sceGxmSetVertexUniformBuffer)                        \
    code(0x0FB972F9, sceKernelGetThreadId)                                \
    code(0xB295EB61, sceKernelGetTLSAddr)                                 \
    code(0x46E7BE7B, sceKernelLockLwMutex)                                \
    code(0xA7819967, sceKernelLockLwMutex)                                \
    code(0x3148C6B6, sceKernelLockLwMutex)                                \
    code(0x6F9C4CC1, sceKernelLockLwMutex)                                \
    code(0xA6A2C915, sceKernelTryLockLwMutex)                             \
    code(0x9EF798C1, sceKernelTryLockLwMutex)                             \
    code(0x91FA6614, sceKernelUnlockLwMutex)                              \
    code(0x499EA781, sceKernelUnlockLwMutex)                              \
    code(0x120AFC8C, sceKernelUnlockLwMutex)                              \
    code(0x14E9DBD7, sceClibMemcpy)                                       \
    code(0x736753C8, sceClibMemmove)                                      \
    code(0x632980D7, sceClibMemset)

extern "C" {
#define NATIVE_IMPORT(nid, name) extern const uint32_t native_import_##name[], native_import_##name##_end[];
NATIVE_IMPORTS(NATIVE_IMPORT)
#undef NATIVE_IMPORT
}

std::span<const uint32_t> native_import_code(uint32_t nid) {
#define NATIVE_IMPORT(import_nid, name) \
    if (nid == import_nid)              \
        return { native_import_##name, native_import_##name##_end };
    NATIVE_IMPORTS(NATIVE_IMPORT)
#undef NATIVE_IMPORT
    return {};
}

void native_make_halt_code(uint32_t *code) {
    code[0] = 0xE51FF004; // ldr pc, [pc, #-4]
    code[1] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&native_halt_entry));
}

// mrc p15, 0, Rt, c13, c0, 3 (TPIDRURO) -> mrc p15, 0, Rt, c13, c0, 2
// (TPIDRURW): opc2 3 -> 2 is bit 5 of the instruction's low byte, in both the
// ARM encoding and the second halfword of the Thumb-2 one.
size_t native_patch_tls_reads(uint8_t *code, size_t size) {
    size_t patched = 0;
    // ARM: word-aligned, any condition.
    for (size_t off = 0; off + 4 <= size; off += 4) {
        uint32_t insn;
        std::memcpy(&insn, code + off, sizeof(insn));
        if ((insn & 0x0FFF0FFF) == 0x0E1D0F70) {
            insn &= ~0x20u;
            std::memcpy(code + off, &insn, sizeof(insn));
            patched++;
        }
    }
    // Thumb-2: halfword-aligned pairs.
    for (size_t off = 0; off + 4 <= size; off += 2) {
        uint16_t hw1, hw2;
        std::memcpy(&hw1, code + off, sizeof(hw1));
        std::memcpy(&hw2, code + off + 2, sizeof(hw2));
        if (hw1 == 0xEE1D && (hw2 & 0x0FFF) == 0x0F70) {
            hw2 &= ~0x20u;
            std::memcpy(code + off + 2, &hw2, sizeof(hw2));
            patched++;
        }
    }
    return patched;
}

// Many Vita games compiled for ARMv7 Cortex-A9 implement spinlocks and atomics
// using bare LDREX*/STREX* pairs without DMB. On ARMv8 Cortex-A57, bare
// exclusives are relaxed and out-of-order loads/stores can reorder across the
// lock. Upgrading paired LDREX*/STREX* (with matching base register and no
// nearby DMB) to ARMv8 AArch32 LDAEX*/STLEX* restores acquire/release ordering
// in place without changing instruction sizes.
size_t native_patch_exclusives(uint8_t *code, size_t size) {
    size_t patched = 0;

    const auto read_u16 = [&](size_t off) {
        uint16_t v;
        std::memcpy(&v, code + off, sizeof(v));
        return v;
    };
    const auto write_u16 = [&](size_t off, uint16_t v) {
        std::memcpy(code + off, &v, sizeof(v));
    };
    const auto read_u32 = [&](size_t off) {
        uint32_t v;
        std::memcpy(&v, code + off, sizeof(v));
        return v;
    };
    const auto write_u32 = [&](size_t off, uint32_t v) {
        std::memcpy(code + off, &v, sizeof(v));
    };

    const auto has_arm_dmb = [&](size_t from, size_t to) {
        const size_t start = (from >= 16) ? (from - 16) : 0;
        const size_t end = std::min(size - 4, to + 16);
        for (size_t o = start; o <= end; o += 4) {
            if ((read_u32(o) & 0xFFFFFFF0u) == 0xF57FF050u)
                return true;
        }
        return false;
    };

    const auto has_thumb_dmb = [&](size_t from, size_t to) {
        const size_t start = (from >= 16) ? (from - 16) : 0;
        const size_t end = std::min(size - 4, to + 16);
        for (size_t o = start; o <= end; o += 2) {
            if (read_u16(o) == 0xF3BFu && (read_u16(o + 2) & 0xFFF0u) == 0x8F50u)
                return true;
        }
        return false;
    };

    // Thumb-2 LDAEX*/STLEX* are UNPREDICTABLE inside an IT block.
    const auto near_thumb_it = [&](size_t off) {
        for (size_t back : { size_t(2), size_t(4), size_t(6) }) {
            if (off >= back) {
                const uint16_t prev = read_u16(off - back);
                if ((prev & 0xFF00u) == 0xBF00u && (prev & 0x000Fu) != 0)
                    return true;
            }
        }
        return false;
    };

    // ARM: word-aligned LDREX{,B,H,D} / STREX{,B,H,D} pairs.
    for (size_t off = 0; off + 4 <= size; off += 4) {
        const uint32_t insn = read_u32(off);
        if ((insn & 0x0F900FFFu) != 0x01900F9Fu || (insn >> 28) == 0xFu)
            continue;
        const uint32_t rn = (insn >> 16) & 0xFu;
        const uint32_t rt = (insn >> 12) & 0xFu;
        const bool is_double = ((insn >> 21) & 3u) == 1u;
        if (rn == 15u || rt == 15u || (is_double && ((rt & 1u) != 0 || rt == 14u)))
            continue;
        const uint32_t store_prefix = ((insn & 0xFFFF0000u) - 0x00100000u) | 0x00000F90u; // same condition, size and base register
        const size_t limit = std::min(off + 36, size - 4);
        for (size_t off2 = off + 4; off2 <= limit; off2 += 4) {
            const uint32_t insn2 = read_u32(off2);
            if ((insn2 & 0xFFFF0FF0u) != store_prefix)
                continue;
            const uint32_t rd = (insn2 >> 12) & 0xFu;
            const uint32_t st = insn2 & 0xFu;
            if (rd == 15u || st == 15u || rd == rn || rd == st)
                continue;
            if (is_double && ((st & 1u) != 0 || st == 14u || rd == st + 1u))
                continue;
            if (!has_arm_dmb(off, off2)) {
                write_u32(off, insn & ~0x100u);
                write_u32(off2, insn2 & ~0x100u);
                patched++;
            }
            break;
        }
    }

    // Thumb-2: halfword-aligned LDREX{,B,H,D} / STREX{,B,H,D} pairs.
    for (size_t off = 0; off + 4 <= size; off += 2) {
        const uint16_t hw1 = read_u16(off);
        const uint16_t hw2 = read_u16(off + 2);

        // Word: LDREX Rt, [Rn, #0]
        if ((hw1 & 0xFFF0u) == 0xE850u && (hw2 & 0x0FFFu) == 0x0F00u) {
            const uint16_t rn = hw1 & 0xFu;
            const uint16_t rt = (hw2 >> 12) & 0xFu;
            if (rn == 15u || rt == 15u || near_thumb_it(off))
                continue;
            const size_t limit = std::min(off + 36, size - 4);
            for (size_t off2 = off + 4; off2 <= limit; off2 += 2) {
                const uint16_t s1 = read_u16(off2);
                const uint16_t s2 = read_u16(off2 + 2);
                if ((s1 & 0xFFF0u) != 0xE840u || (s1 & 0xFu) != rn || (s2 & 0x00FFu) != 0)
                    continue;
                const uint16_t st = (s2 >> 12) & 0xFu;
                const uint16_t sd = (s2 >> 8) & 0xFu;
                if (st == 15u || sd == 15u || sd == rn || sd == st || near_thumb_it(off2))
                    continue;
                if (!has_thumb_dmb(off, off2)) {
                    write_u16(off, hw1 | 0x0080u);
                    write_u16(off + 2, static_cast<uint16_t>((hw2 & 0xF000u) | 0x0FEFu));
                    write_u16(off2, s1 | 0x0080u);
                    write_u16(off2 + 2, static_cast<uint16_t>((s2 & 0xF000u) | 0x0FE0u | sd));
                    patched++;
                    off += 2;
                }
                break;
            }
            continue;
        }

        // Byte / Halfword: LDREXB / LDREXH Rt, [Rn]
        if ((hw1 & 0xFFF0u) == 0xE8D0u && ((hw2 & 0x0FFFu) == 0x0F4Fu || (hw2 & 0x0FFFu) == 0x0F5Fu)) {
            const uint16_t rn = hw1 & 0xFu;
            const uint16_t rt = (hw2 >> 12) & 0xFu;
            const uint16_t sub = hw2 & 0x0FF0u;
            if (rn == 15u || rt == 15u || near_thumb_it(off))
                continue;
            const size_t limit = std::min(off + 36, size - 4);
            for (size_t off2 = off + 4; off2 <= limit; off2 += 2) {
                const uint16_t s1 = read_u16(off2);
                const uint16_t s2 = read_u16(off2 + 2);
                if ((s1 & 0xFFF0u) != 0xE8C0u || (s1 & 0xFu) != rn || (s2 & 0x0FF0u) != sub)
                    continue;
                const uint16_t st = (s2 >> 12) & 0xFu;
                const uint16_t sd = s2 & 0xFu;
                if (st == 15u || sd == 15u || sd == rn || sd == st || near_thumb_it(off2))
                    continue;
                if (!has_thumb_dmb(off, off2)) {
                    write_u16(off + 2, hw2 | 0x0080u);
                    write_u16(off2 + 2, s2 | 0x0080u);
                    patched++;
                    off += 2;
                }
                break;
            }
            continue;
        }

        // Doubleword: LDREXD Rt, Rt2, [Rn]
        if ((hw1 & 0xFFF0u) == 0xE8D0u && (hw2 & 0x00FFu) == 0x007Fu) {
            const uint16_t rn = hw1 & 0xFu;
            const uint16_t rt = (hw2 >> 12) & 0xFu;
            const uint16_t rt2 = (hw2 >> 8) & 0xFu;
            if (rn == 15u || rt == 15u || rt2 == 15u || rt == rt2 || near_thumb_it(off))
                continue;
            const size_t limit = std::min(off + 36, size - 4);
            for (size_t off2 = off + 4; off2 <= limit; off2 += 2) {
                const uint16_t s1 = read_u16(off2);
                const uint16_t s2 = read_u16(off2 + 2);
                if ((s1 & 0xFFF0u) != 0xE8C0u || (s1 & 0xFu) != rn || (s2 & 0x00F0u) != 0x0070u)
                    continue;
                const uint16_t st = (s2 >> 12) & 0xFu;
                const uint16_t st2 = (s2 >> 8) & 0xFu;
                const uint16_t sd = s2 & 0xFu;
                if (st == 15u || st2 == 15u || sd == 15u || st == st2 || sd == rn || sd == st || sd == st2 || near_thumb_it(off2))
                    continue;
                if (!has_thumb_dmb(off, off2)) {
                    write_u16(off + 2, hw2 | 0x0080u);
                    write_u16(off2 + 2, s2 | 0x0080u);
                    patched++;
                    off += 2;
                }
                break;
            }
        }
    }

    return patched;
}
